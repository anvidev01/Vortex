// vortex/platform.hpp -- the hardware constants everything else is built on.
//
// These are not portability boilerplate. Getting kCacheLine wrong silently
// changes the packing density of the order book, and getting kCoherenceStride
// wrong silently reintroduces false sharing. Both are asserted at build time
// against the host where possible.
#pragma once

#include <cstddef>
#include <cstdint>
#include <version>

namespace vtx {

// ─── Cache geometry ─────────────────────────────────────────────────────────
// The line size is a *layout* parameter: it decides how many price levels
// share a line. It differs by platform and the difference is not small --
// Apple silicon is 128 B, which packs eight 16 B levels per line where
// x86-64 packs four.
#if defined(VTX_CACHE_LINE)
inline constexpr std::size_t kCacheLine = VTX_CACHE_LINE;
#elif defined(__APPLE__) && defined(__aarch64__)
inline constexpr std::size_t kCacheLine = 128;   // M-series: 128 B lines
#else
inline constexpr std::size_t kCacheLine = 64;    // x86-64, most AArch64 servers
#endif

// The *sharing* parameter, deliberately separate and deliberately larger.
// 128 B covers Intel's L2 adjacent-line prefetcher (which pulls the sibling of
// the 128 B-aligned pair) and Apple's 128 B line in one constant. Use this for
// anything two cores touch; use kCacheLine for single-owner layout.
inline constexpr std::size_t kCoherenceStride = 128;

static_assert(kCoherenceStride >= kCacheLine,
              "the sharing stride must cover at least one line");

// ─── Spin hint ──────────────────────────────────────────────────────────────
// Never sched_yield() on an isolated core: a 1-5 us context switch plus a cold
// cache on return. This is the back-off hint instead.
[[gnu::always_inline]] inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    // No hint available: still emit a compiler barrier so the spin re-loads.
    __asm__ __volatile__("" ::: "memory");
#endif
}

// ─── Timestamp counter ──────────────────────────────────────────────────────
// Free-running, monotonic, and cheap. NOT wall clock: the engine must never
// make a state transition depend on this (see the determinism rules) -- it is
// for measurement only.
[[gnu::always_inline]] inline std::uint64_t tsc() noexcept {
#if defined(__x86_64__)
    return __builtin_ia32_rdtsc();
#elif defined(__aarch64__)
    std::uint64_t v;
    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(v) :: "memory");
    return v;
#else
#   error "no timestamp counter for this target"
#endif
}

// Ticks per second, for converting tsc() deltas to nanoseconds.
// On AArch64 the generic timer reports its own frequency. On x86-64 the TSC
// frequency is not architecturally discoverable and must be calibrated at
// startup against a known clock -- do that once, never in the hot path.
inline std::uint64_t tsc_hz() noexcept {
#if defined(__aarch64__)
    std::uint64_t f;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(f) :: "memory");
    return f;
#else
    return 0;   // caller must calibrate; see bench/calibrate.
#endif
}

// ─── Branch hints ───────────────────────────────────────────────────────────
#define VTX_LIKELY(x)   (__builtin_expect(!!(x), 1))
#define VTX_UNLIKELY(x) (__builtin_expect(!!(x), 0))

}  // namespace vtx
