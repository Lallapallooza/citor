#pragma once

#include <atomic>
#include <cstdint>

#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <ctime>
#elif defined(_WIN32)
// `WaitOnAddress` / `WakeByAddress[Single|All]` model the same parking
// protocol as Linux's `FUTEX_WAIT_PRIVATE`: the kernel reads `*addr` and
// suspends iff it still equals the caller-supplied compare value. Available
// since Windows 8. The symbols live in `api-ms-win-core-synch-l1-2-0.dll`
// (linker resolves through `Synchronization.lib`).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <synchapi.h>
#pragma comment(lib, "Synchronization.lib")
#else
#include <array>              // IWYU pragma: keep
#include <condition_variable> // IWYU pragma: keep
#include <cstddef>            // IWYU pragma: keep
#include <mutex>              // IWYU pragma: keep
#include <new>                // IWYU pragma: keep
#endif

namespace citor::detail {

#ifdef __linux__

/// Wrap `FUTEX_WAIT_PRIVATE` so the caller goes to sleep when |addr| still
/// equals |expected|.
///
/// The pool drives parking through a raw `syscall(SYS_futex, ...,
/// FUTEX_WAIT_PRIVATE, ...)` call so we control the protocol end-to-end.
/// `std::atomic::wait` is unusable: libc++ PR146267 (lost-wakeup) and libstdc++
/// PR122878 (`__spin_until_impl` regression) compromise its reliability across
/// the libc versions our consumers ship.
///
/// Lost-wakeup defense lives at the call site: re-check the source-of-truth
/// `generation` counter before invoking this function and again after it
/// returns. The 32-bit `futexWord` is a parking token only; correctness is
/// anchored on the 64-bit `generation`.
///
/// |addr| is the atomic word the kernel monitors. It must outlive the caller's
/// wait. |expected| is the value at the time of suspension: the kernel returns
/// immediately with `EAGAIN` if `*addr != expected`, which is what closes the
/// classic lost-wakeup race. |timeout| is an optional relative timeout. When
/// it is `nullptr`, the call blocks indefinitely.
///
/// Returns the raw `syscall` result: negative on error with `errno` set, zero
/// on a successful wake.
inline long futexWaitPrivate(std::atomic<std::uint32_t> *addr,
                             std::uint32_t expected,
                             const struct timespec *timeout) noexcept {
  return syscall(SYS_futex, reinterpret_cast<std::uint32_t *>(addr),
                 FUTEX_WAIT_PRIVATE, expected, timeout, nullptr, 0);
}

/// Wrap `FUTEX_WAKE_PRIVATE` to wake up to |n| parked waiters on |addr|.
///
/// Pass `INT_MAX` for |n| to broadcast (the shutdown path does this). Every
/// wake on the pool's `futexWord` is paired with a release-store on the
/// source-of-truth state the parked thread is about to re-check. The
/// `futexWord` bump that precedes the wake is a release-store too; the parking
/// thread's acquire load of its token pairs with it.
///
/// |addr| identifies the wait queue. |n| caps how many waiters to wake.
/// Returns the number of waiters actually woken, or a negative value on
/// error.
inline long futexWakePrivate(std::atomic<std::uint32_t> *addr, int n) noexcept {
  return syscall(SYS_futex, reinterpret_cast<std::uint32_t *>(addr),
                 FUTEX_WAKE_PRIVATE, n, nullptr, nullptr, 0);
}

#elif defined(_WIN32)

/// Windows peer of `FUTEX_WAIT_PRIVATE`. `WaitOnAddress` reads `*addr`,
/// compares against `*expected`, and suspends only when they match;
/// per-address wait queue, no process-global contention. Returns 0 on
/// success (wake or mismatch), `-1` on failure. Caller re-checks the
/// source-of-truth atomic after wake.
inline long futexWaitPrivate(std::atomic<std::uint32_t> *addr,
                             std::uint32_t expected,
                             const void *timeout) noexcept {
  (void)timeout;
  std::uint32_t compare = expected;
  // Bounded 1 ms re-park instead of `INFINITE`: gives the worker a
  // periodic chance to observe shutdown or a mailbox update that
  // raced the wake. Caller re-parks when nothing is pending. Linux's
  // `FUTEX_WAIT` is driven by the explicit wake and stays on
  // `INFINITE`.
  constexpr DWORD kWindowsParkTimeoutMs = 1U;
  const BOOL ok = ::WaitOnAddress(static_cast<volatile VOID *>(addr), &compare,
                                  sizeof(std::uint32_t), kWindowsParkTimeoutMs);
  return ok ? 0 : -1;
}

/// Windows peer of `FUTEX_WAKE_PRIVATE`. `WakeByAddressAll` wakes every
/// waiter parked on `addr`. Caller must publish the source-of-truth
/// state before invoking, so a freshly-parked waiter either observes
/// the update or is woken.
inline long futexWakePrivate(std::atomic<std::uint32_t> *addr, int n) noexcept {
  // Collapse any `n >= 2` request to a single `WakeByAddressAll`:
  // `WakeByAddressSingle` has no batched variant, so an N-fold loop
  // would issue N separate wakes. Broadcast wakes the queue in one
  // call; spurious wakees re-park on their next mailbox check.
  // `n == 1` still uses `WakeByAddressSingle` to avoid disturbing a
  // second parked waiter.
  if (n <= 0) {
    return 0;
  }
  if (n == 1) {
    ::WakeByAddressSingle(static_cast<PVOID>(addr));
    return 0;
  }
  ::WakeByAddressAll(static_cast<PVOID>(addr));
  return 0;
}

#else

/// Portable parking fallback used outside Linux and Windows.
///
/// The Linux build relies on raw futex syscalls; the Windows build uses
/// `WaitOnAddress`. Every other target (macOS, BSDs, ...) emulates the same
/// wait/wake contract with a process-local `std::condition_variable`. The
/// fallback does not promise sub-microsecond wakeup latency; it exists so
/// the headers compile and tests run.
struct FutexFallbackState {
  /// Serialises the wait/wake handshake on the shared condition variable.
  std::mutex mtx;
  /// Condition variable used by both the wait and the wake side.
  std::condition_variable cv;
};

/// Access the shared fallback parking state on targets outside Linux and
/// Windows.
///
/// The state lives in immortal static storage initialized on first call and
/// intentionally skips destruction at process exit. Any `ThreadPool` with
/// static storage duration that was constructed before the first wait or wake
/// call can therefore complete `futexWakePrivate` during static teardown
/// without locking a destroyed `std::mutex`, matching the process lifetime of
/// kernel futex tables on Linux and `WaitOnAddress` on Windows.
///
/// Callers always recheck their atomic generation counter after returning from
/// a wait, so spurious wakeups across pools are safe.
///
/// Returns a reference to the shared fallback state.
inline FutexFallbackState &futexFallbackState() noexcept {
  alignas(FutexFallbackState) static std::array<std::byte,
                                                sizeof(FutexFallbackState)>
      storage{};
  static auto *const state =
      ::new (static_cast<void *>(storage.data())) FutexFallbackState();
  return *state;
}

/// Generic fallback that mirrors the Linux `FUTEX_WAIT_PRIVATE` contract.
///
/// The function checks |addr| against |expected| before parking. It returns
/// immediately when the load disagrees. It ignores |timeout|. The fallback
/// wait is unbounded.
///
/// Always returns zero. Callers re-check the source-of-truth atomic after
/// wake.
inline long futexWaitPrivate(std::atomic<std::uint32_t> *addr,
                             std::uint32_t expected,
                             const void *timeout) noexcept {
  (void)timeout;
  auto &state = futexFallbackState();
  std::unique_lock<std::mutex> lock(state.mtx);
  if (addr->load(std::memory_order_acquire) != expected) {
    return 0;
  }
  state.cv.wait(lock);
  return 0;
}

/// Generic fallback that mirrors the Linux `FUTEX_WAKE_PRIVATE` contract.
///
/// |addr| identifies the wait queue and |n| hints at how many waiters to wake.
/// The fallback ignores both and always broadcasts.
///
/// Always returns zero. The fallback does not report exact wake counts.
inline long futexWakePrivate(std::atomic<std::uint32_t> *addr, int n) noexcept {
  (void)addr;
  (void)n;
  auto &state = futexFallbackState();
  {
    const std::lock_guard<std::mutex> lock(state.mtx);
  }
  state.cv.notify_all();
  return 0;
}

#endif

} // namespace citor::detail
