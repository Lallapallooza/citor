#pragma once

// Attribute names that steer inlining and code placement, spelled for the
// compiler in use. Each macro goes inside an attribute specifier:
//
//   [[CITOR_ALWAYS_INLINE]] inline void f();
//   [[CITOR_COLD, CITOR_NOINLINE]] void g();
//
//   CITOR_ALWAYS_INLINE  inline the function into every caller
//   CITOR_NOINLINE       never inline the function
//   CITOR_HOT            hot path: optimize harder, place with other hot code
//   CITOR_COLD           rarely called: optimize for size, place away from
//                        the hot code
//   CITOR_FLATTEN        inline every call inside the function
//
// GCC and Clang (clang-cl included) get the `gnu::` attribute. MSVC does not
// know those and reports each one as C5030 ("attribute is not recognized") in
// every translation unit that includes a citor header. There the macros are
// empty, which leaves `[[]]` or `[[, ]]`: both are valid, empty specifiers.
// MSVC then inlines by its own cost model, as it did when it skipped the
// attributes.

#if defined(_MSC_VER) && !defined(__clang__)
#define CITOR_ALWAYS_INLINE
#define CITOR_NOINLINE
#define CITOR_HOT
#define CITOR_COLD
#define CITOR_FLATTEN
#else
#define CITOR_ALWAYS_INLINE gnu::always_inline
#define CITOR_NOINLINE gnu::noinline
#define CITOR_HOT gnu::hot
#define CITOR_COLD gnu::cold
#define CITOR_FLATTEN gnu::flatten
#endif
