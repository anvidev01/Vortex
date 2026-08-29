// vortex/seqlock.hpp -- Phase 3, the read side of publication.
//
// One writer, many readers, and readers never write. A reader-side mutex or
// shared refcount would steal the cache line from the engine and stall the
// match loop for a cross-core round trip; a seqlock inverts that cost. Readers
// only load, and retry if the version moved under them. The writer never waits.
//
// The payload is held as relaxed atomics rather than plain fields. That is not
// pedantry: plain loads racing with the writer's plain stores are a data race
// under the C++ memory model, which makes the whole codebase un-TSan-able.
// Codegen for word-sized relaxed atomics is identical on x86-64 and AArch64.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "vortex/platform.hpp"

namespace vtx {

template <class T>
class alignas(kCoherenceStride) Seqlock {
    static_assert(std::is_trivially_copyable_v<T>);
    static constexpr std::size_t kWords = (sizeof(T) + 7) / 8;

public:
    void store(const T& v) noexcept {
        const auto s = seq_.load(std::memory_order_relaxed);   // sole writer
        seq_.store(s + 1, std::memory_order_relaxed);          // odd: in flight
        std::atomic_thread_fence(std::memory_order_release);   // keep the odd
                                                               // store above the
        std::uint64_t buf[kWords]{};                           // payload writes
        std::memcpy(buf, &v, sizeof(T));
        for (std::size_t i = 0; i < kWords; ++i)
            word_[i].store(buf[i], std::memory_order_relaxed);

        seq_.store(s + 2, std::memory_order_release);          // even: valid
    }

    // Returns false if the writer was mid-update for the whole spin budget.
    // The caller's policy -- reuse the last good quote, or skip the tick -- is
    // a business decision and does not belong in here.
    [[nodiscard]] bool load(T& out, int spins = 16) const noexcept {
        for (int i = 0; i < spins; ++i) {
            const auto s0 = seq_.load(std::memory_order_acquire);
            if (s0 & 1u) { cpu_relax(); continue; }             // write in flight

            std::uint64_t buf[kWords];
            for (std::size_t w = 0; w < kWords; ++w)
                buf[w] = word_[w].load(std::memory_order_relaxed);

            std::atomic_thread_fence(std::memory_order_acquire); // payload before
                                                                 // the recheck
            if (seq_.load(std::memory_order_relaxed) == s0) {
                std::memcpy(&out, buf, sizeof(T));
                return true;
            }
            cpu_relax();
        }
        return false;
    }

    [[nodiscard]] std::uint64_t version() const noexcept {
        return seq_.load(std::memory_order_acquire);
    }

private:
    std::atomic<std::uint64_t>                    seq_{0};
    std::array<std::atomic<std::uint64_t>, kWords> word_{};
};

}  // namespace vtx
