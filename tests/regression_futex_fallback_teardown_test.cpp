// Regression test for static teardown ordering on targets that use the
// fallback parking state outside Linux and Windows. A static ThreadPool holder
// constructed before the first wait or wake call is destroyed after any normal
// function local static initialized during dispatch. Keeping the fallback
// parking state alive for the lifetime of the process lets ~ThreadPool finish
// cleanly during static teardown.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <thread>

#include "citor/hints.h"
#include "citor/thread_pool.h"

using citor::HintsDefaults;
using citor::ThreadPool;

namespace {

// Constructed before main so its destructor runs after any lazy function local
// static initialized during test execution.
std::unique_ptr<ThreadPool> gStaticPool;

} // namespace

TEST(RegressionFutexFallbackTeardown,
     StaticUniquePtrPoolExitsCleanlyAfterDispatch) {
  constexpr std::size_t kItems = 64;
  gStaticPool = std::make_unique<ThreadPool>(std::size_t{4});
  std::atomic<std::size_t> visited{0};
  gStaticPool->parallelFor<HintsDefaults>(
      std::size_t{0}, kItems, [&visited](std::size_t lo, std::size_t hi) {
        visited.fetch_add(hi - lo, std::memory_order_relaxed);
      });
  EXPECT_EQ(visited.load(std::memory_order_relaxed), kItems);
  // Let idle workers exhaust their spin budget and park so the fallback
  // parking state is guaranteed to initialize before a second dispatch wakes
  // them and before main returns.
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  gStaticPool->parallelFor<HintsDefaults>(
      std::size_t{0}, kItems, [&visited](std::size_t lo, std::size_t hi) {
        visited.fetch_add(hi - lo, std::memory_order_relaxed);
      });
  EXPECT_EQ(visited.load(std::memory_order_relaxed), kItems * std::size_t{2});
  // Leave gStaticPool populated so ~ThreadPool executes during static teardown
  // after main returns.
}
