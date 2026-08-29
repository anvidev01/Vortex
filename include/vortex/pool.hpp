// vortex/pool.hpp -- Phase 2 deliverable.
//
// Fixed-capacity object pool. All storage is reserved up front; the freelist
// lives inside the free slots, so there is no side table and no extra cache
// line to traverse. acquire() and release() are a handful of instructions with
// no branch on the common path and no call to the allocator, ever.
//
// The pool is large. Place it in an arena (see reserve_arena) or a static, not
// on the stack.
#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

#include "vortex/platform.hpp"
#include "vortex/types.hpp"

namespace vtx {

// A checked, external-facing reference: generation in the high 32 bits, slot
// index in the low 32. Held by the OrderId index at the system boundary. The
// hot path inside the book uses the raw 32-bit OrderRef instead -- that is what
// keeps LevelAggregate at 16 bytes.
struct Handle {
    std::uint64_t bits{~std::uint64_t{0}};

    [[gnu::always_inline]] constexpr OrderRef      ref() const noexcept { return OrderRef(bits); }
    [[gnu::always_inline]] constexpr std::uint32_t gen() const noexcept { return std::uint32_t(bits >> 32); }
    [[gnu::always_inline]] constexpr bool valid()      const noexcept { return bits != ~std::uint64_t{0}; }

    friend constexpr bool operator==(Handle a, Handle b) noexcept { return a.bits == b.bits; }
};
inline constexpr Handle kNoHandle{};

template <class T, std::uint32_t Capacity>
class ObjectPool {
    static_assert(Capacity > 0 && Capacity < kNoRef, "capacity must leave kNoRef free");

    // Both members are trivial, so Slot is trivial and the array is left
    // uninitialised: startup does not touch 64 MiB it is about to overwrite.
    union Slot {
        std::uint32_t next;                        // live only while free
        alignas(T) std::byte storage[sizeof(T)];
    };

public:
    using value_type = T;
    static constexpr OrderRef kNull    = kNoRef;
    static constexpr std::uint32_t kCap = Capacity;

    ObjectPool() noexcept { build_freelist(); }
    ObjectPool(const ObjectPool&)            = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    ~ObjectPool() {
        // An odd generation means the slot is live. The engine's pool outlives
        // the process, but tests and replays create and drop pools, and a pool
        // that leaks destructor calls is a pool you cannot test with.
        if constexpr (!std::is_trivially_destructible_v<T>)
            for (std::uint32_t i = 0; i < Capacity; ++i)
                if (gen_[i] & 1u) at(i).~T();
    }

    // ── hot path ────────────────────────────────────────────────────────────
    template <class... Args>
    [[nodiscard]] OrderRef acquire(Args&&... a)
        noexcept(std::is_nothrow_constructible_v<T, Args...>)
    {
        const OrderRef r = free_head_;
        if (VTX_UNLIKELY(r == kNull)) return kNull;   // reject the order and say
        free_head_ = slot_[r].next;                   // so. NEVER fall back to
        ::new (static_cast<void*>(slot_[r].storage))  // operator new: a
            T(std::forward<Args>(a)...);              // "temporary" fallback is
        ++gen_[r];                                    // an unbounded spike
        ++live_;                                      // waiting for the busiest
        return r;                                     // second of the day.
    }

    void release(OrderRef r) noexcept {
        at(r).~T();
        ++gen_[r];                   // now even: any outstanding Handle is stale
        slot_[r].next = free_head_;  // LIFO -- the slot we just touched is still
        free_head_    = r;           // in L1, so the next acquire is a hit. FIFO
        --live_;                     // guarantees a cold miss on every reuse.
    }

    // Unchecked. For code that already holds a ref the book itself produced.
    [[nodiscard, gnu::always_inline]] T& at(OrderRef r) noexcept {
        return *std::launder(reinterpret_cast<T*>(slot_[r].storage));
    }
    [[nodiscard, gnu::always_inline]] const T& at(OrderRef r) const noexcept {
        return *std::launder(reinterpret_cast<const T*>(slot_[r].storage));
    }

    // ── boundary path ───────────────────────────────────────────────────────
    [[nodiscard]] Handle handle(OrderRef r) const noexcept {
        return Handle{(std::uint64_t(gen_[r]) << 32) | r};
    }

    // Returns nullptr if the handle is stale -- the slot was released and
    // possibly reused. This is the check that turns a use-after-free into a
    // failed lookup instead of a fill against a different participant's order.
    [[nodiscard]] T* resolve(Handle h) noexcept {
        if (VTX_UNLIKELY(!h.valid() || h.ref() >= Capacity)) return nullptr;
        if (VTX_UNLIKELY(gen_[h.ref()] != h.gen() || !(h.gen() & 1u))) return nullptr;
        return &at(h.ref());
    }

    // ── startup ─────────────────────────────────────────────────────────────
    // Call once, AFTER pinning the thread. NUMA first-touch binds each page to
    // the node of the thread that writes it first, so the order matters.
    void prefault() noexcept {
        for (std::uint32_t i = 0; i < Capacity; ++i) {
            reinterpret_cast<volatile std::byte&>(slot_[i].storage[0]) = std::byte{};
            gen_[i] = 0;
        }
        build_freelist();
    }

    [[nodiscard]] std::uint32_t live()     const noexcept { return live_; }
    [[nodiscard]] std::uint32_t headroom() const noexcept { return Capacity - live_; }
    static constexpr std::size_t footprint() noexcept {
        return sizeof(slot_) + sizeof(gen_);
    }

private:
    void build_freelist() noexcept {
        for (std::uint32_t i = 0; i + 1 < Capacity; ++i) slot_[i].next = i + 1;
        slot_[Capacity - 1].next = kNull;
        free_head_ = 0;          // ascending chain: the first pass through the
        live_      = 0;          // pool walks memory in stride order, which the
    }                            // L2 streamer can actually follow.

    alignas(kCacheLine) Slot          slot_[Capacity];
    alignas(kCacheLine) std::uint32_t gen_[Capacity]{};   // odd = live, even = free
    OrderRef      free_head_{kNull};
    std::uint32_t live_{0};
};

}  // namespace vtx
