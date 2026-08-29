// vortex/wire.hpp -- Phase 4, the half of ingress that is not Linux-specific.
//
// Never reinterpret_cast a packet buffer into a struct. The wire has no padding
// and your struct does; the wire is big-endian and your CPU is not; the buffer
// is not aligned for the struct's members; and strict aliasing makes it UB even
// while it appears to work -- until -O3 and a compiler upgrade decide otherwise,
// in production, on one message type.
//
// memcpy of a fixed small size is not a function call. It compiles to a single
// load, and the byte swap to a single BSWAP/REV. There is no performance
// argument for the cast, only a typing convenience.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "vortex/platform.hpp"
#include "vortex/types.hpp"

namespace vtx::wire {

[[gnu::always_inline]] inline std::uint16_t be16(const std::byte* p) noexcept {
    std::uint16_t v; std::memcpy(&v, p, 2); return __builtin_bswap16(v);
}
[[gnu::always_inline]] inline std::uint32_t be32(const std::byte* p) noexcept {
    std::uint32_t v; std::memcpy(&v, p, 4); return __builtin_bswap32(v);
}
[[gnu::always_inline]] inline std::uint64_t be64(const std::byte* p) noexcept {
    std::uint64_t v; std::memcpy(&v, p, 8); return __builtin_bswap64(v);
}

[[gnu::always_inline]] inline void put16(std::byte* p, std::uint16_t v) noexcept {
    v = __builtin_bswap16(v); std::memcpy(p, &v, 2);
}
[[gnu::always_inline]] inline void put32(std::byte* p, std::uint32_t v) noexcept {
    v = __builtin_bswap32(v); std::memcpy(p, &v, 4);
}
[[gnu::always_inline]] inline void put64(std::byte* p, std::uint64_t v) noexcept {
    v = __builtin_bswap64(v); std::memcpy(p, &v, 8);
}

// ─── Message layout ─────────────────────────────────────────────────────────
// Fixed length, fields on natural offsets, no optional fields on the hot path.
// The format is designed to make the decoder branchless, not to save bytes.
//
//   0  u16  length        16  u32  instrument    32  u64  client_ts
//   2  u16  type          20  i32  price (ticks) 40  u64  reserved
//   4  u32  seq           24  u32  qty
//   8  u64  order_id      28  u8   side  29..31 reserved
enum class MsgType : std::uint16_t { New = 1, Cancel = 2, Replace = 3 };

inline constexpr std::size_t kMsgSize = 48;

struct NewOrder {
    std::uint32_t seq;
    OrderId       id;
    std::uint32_t instrument;
    Price         px;
    Qty           qty;
    Side          side;
    std::uint64_t client_ts;
};

enum class DecodeError : std::uint8_t { Ok, Truncated, BadLength, BadType, BadSide };

// One length check up front, then fixed-offset lifts straight into registers.
// No loop, no branch on field layout, no copy of the payload.
[[nodiscard]] inline DecodeError decode(std::span<const std::byte> p,
                                        NewOrder& o) noexcept {
    if (VTX_UNLIKELY(p.size() < kMsgSize)) return DecodeError::Truncated;
    const std::byte* b = p.data();

    if (VTX_UNLIKELY(be16(b) != kMsgSize))              return DecodeError::BadLength;
    if (VTX_UNLIKELY(be16(b + 2) != std::uint16_t(MsgType::New)))
        return DecodeError::BadType;

    o.seq        = be32(b + 4);
    o.id         = be64(b + 8);
    o.instrument = be32(b + 16);
    o.px         = Price(be32(b + 20));
    o.qty        = be32(b + 24);
    o.client_ts  = be64(b + 32);

    const auto s = std::to_integer<unsigned char>(b[28]);
    if (VTX_UNLIKELY(s != 'B' && s != 'S'))             return DecodeError::BadSide;
    o.side = (s == 'B') ? Side::Bid : Side::Ask;
    return DecodeError::Ok;
}

// Egress uses the same layout in reverse. Kept here so the two can never drift.
inline void encode(const NewOrder& o, std::span<std::byte> out) noexcept {
    std::byte* b = out.data();
    std::memset(b, 0, kMsgSize);
    put16(b,      std::uint16_t(kMsgSize));
    put16(b + 2,  std::uint16_t(MsgType::New));
    put32(b + 4,  o.seq);
    put64(b + 8,  o.id);
    put32(b + 16, o.instrument);
    put32(b + 20, std::uint32_t(o.px));
    put32(b + 24, o.qty);
    b[28] = std::byte(o.side == Side::Bid ? 'B' : 'S');
    put64(b + 32, o.client_ts);
}

}  // namespace vtx::wire
