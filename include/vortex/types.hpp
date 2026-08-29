// vortex/types.hpp -- the scalar vocabulary of the engine.
#pragma once

#include <cstdint>

namespace vtx {

// Prices are integer TICK INDICES, not currency. Conversion from the wire
// representation (cents, pips, whatever the venue uses) happens exactly once,
// at decode. Two reasons, both load-bearing:
//   1. level_index() becomes a subtraction instead of a division by a runtime
//      tick size -- 1 cycle instead of 20-40.
//   2. Nothing downstream can round. Floating point never enters a state
//      transition, which is what makes deterministic replay possible at all.
using Price = std::int32_t;

using Qty     = std::uint32_t;
using OrderId = std::uint64_t;   // participant-facing identity, from the wire

// A slot index into an ObjectPool, not a pointer. Half the width, so a level
// packs into 16 B; bounds-checkable; and it survives being memcpy'd into a
// checkpoint file or a shared-memory segment unchanged.
using OrderRef = std::uint32_t;

inline constexpr OrderRef      kNoRef   = 0xFFFF'FFFFu;
inline constexpr std::uint32_t kNoLevel = 0xFFFF'FFFFu;

enum class Side : std::uint8_t { Bid = 0, Ask = 1 };

[[gnu::always_inline]] inline constexpr Side opposite(Side s) noexcept {
    return s == Side::Bid ? Side::Ask : Side::Bid;
}

}  // namespace vtx
