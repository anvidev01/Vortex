// vortex/spsc.hpp -- Phase 3 deliverable.
//
// Single-producer / single-consumer ring. Wait-free on both sides: no CAS, no
// lock-prefixed instruction, no mutex fallback. On x86-64 the acquire/release
// pair compiles to a plain MOV, so the *ordering* is free -- the cache
// coherence traffic is not, and the cached peer indices are what cut it.
#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <type_traits>

#include "vortex/platform.hpp"

namespace vtx {

template <class T, std::size_t Capacity>
class SpscRing {
    static_assert(std::has_single_bit(Capacity), "power of two: mask, never %");
    static_assert(std::is_trivially_copyable_v<T>, "no allocation, no destructor");
    static_assert(Capacity >= 2);

    static constexpr std::size_t kMask = Capacity - 1;

    // The producer's index and its cached copy of the consumer's index sit
    // deliberately TOGETHER -- one core touches both. Only the producer /
    // consumer boundary gets a stride, and that stride is 128 B to defeat
    // Intel's adjacent-line prefetcher, not the 64 the standard constant says.
    struct alignas(kCoherenceStride) Producer {
        std::atomic<std::size_t> write_pos{0};
        std::size_t              cached_read{0};
    };
    struct alignas(kCoherenceStride) Consumer {
        std::atomic<std::size_t> read_pos{0};
        std::size_t              cached_write{0};
    };

public:
    using value_type = T;
    static constexpr std::size_t kCapacity = Capacity;

    SpscRing()                           = default;
    SpscRing(const SpscRing&)            = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    // ── producer side ───────────────────────────────────────────────────────
    [[nodiscard]] bool try_push(const T& v) noexcept {
        const std::size_t w = p_.write_pos.load(std::memory_order_relaxed);
        if (VTX_UNLIKELY(w - p_.cached_read >= Capacity)) {          // maybe full
            p_.cached_read = c_.read_pos.load(std::memory_order_acquire);
            if (w - p_.cached_read >= Capacity) return false;        // really full
        }
        slot_[w & kMask] = v;
        // Release: every byte written to slot_ above is visible to a consumer
        // that acquire-loads this value. Drop it and the consumer legally reads
        // a torn payload on AArch64 -- and, silently, never on x86-64.
        p_.write_pos.store(w + 1, std::memory_order_release);
        return true;
    }

    // ── consumer side ───────────────────────────────────────────────────────
    [[nodiscard]] bool try_pop(T& out) noexcept {
        const std::size_t r = c_.read_pos.load(std::memory_order_relaxed);
        if (VTX_UNLIKELY(r == c_.cached_write)) {                    // maybe empty
            c_.cached_write = p_.write_pos.load(std::memory_order_acquire);
            if (r == c_.cached_write) return false;                  // really empty
        }
        out = slot_[r & kMask];
        c_.read_pos.store(r + 1, std::memory_order_release);
        return true;
    }

    // Drain a burst under ONE pair of coherence misses instead of one pair per
    // message. Under a 200k-message burst that is the difference between two
    // cross-core round trips and two hundred thousand of them.
    template <class Fn>
    std::size_t drain(Fn&& fn, std::size_t budget) noexcept {
        const std::size_t r = c_.read_pos.load(std::memory_order_relaxed);
        c_.cached_write = p_.write_pos.load(std::memory_order_acquire);
        std::size_t n = c_.cached_write - r;
        if (n > budget) n = budget;          // bound the burst, or egress and
        for (std::size_t i = 0; i < n; ++i)  // timers never get serviced
            fn(static_cast<const T&>(slot_[(r + i) & kMask]));
        if (n) c_.read_pos.store(r + n, std::memory_order_release);
        return n;
    }

    // Unsigned wraparound is well defined, so (w - r) stays correct forever:
    // no "one slot always empty" tax, and no modulo in the fast path.
    [[nodiscard]] std::size_t size_approx() const noexcept {
        return p_.write_pos.load(std::memory_order_acquire)
             - c_.read_pos.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool empty_approx() const noexcept { return size_approx() == 0; }
    static constexpr std::size_t capacity() noexcept { return Capacity; }

private:
    Producer p_;
    Consumer c_;
    alignas(kCoherenceStride) std::array<T, Capacity> slot_{};
};

}  // namespace vtx
