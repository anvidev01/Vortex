#include "harness.hpp"
#include "vortex/wire.hpp"

#include <cstring>
#include <random>
#include <vector>

using namespace vtx;
using namespace vtx::wire;

TEST(wire_round_trips_every_field) {
    std::byte buf[kMsgSize];
    const NewOrder in{7, 0xDEAD'BEEF'CAFE'1234ull, 99, -12345, 500, Side::Ask,
                      0x0102'0304'0506'0708ull};
    encode(in, buf);

    NewOrder out{};
    CHECK(decode(buf, out) == DecodeError::Ok);
    CHECK_EQ(out.seq, in.seq);
    CHECK_EQ(out.id, in.id);
    CHECK_EQ(out.instrument, in.instrument);
    CHECK_EQ(out.px, in.px);                 // negative tick index survives
    CHECK_EQ(out.qty, in.qty);
    CHECK(out.side == in.side);
    CHECK_EQ(out.client_ts, in.client_ts);
}

TEST(wire_is_big_endian_on_the_bytes) {
    std::byte buf[kMsgSize];
    NewOrder in{}; in.id = 0x0011'2233'4455'6677ull; in.px = 1; in.qty = 1;
    in.side = Side::Bid;
    encode(in, buf);
    // Byte order is a wire contract, so assert on the bytes, not a round trip.
    const unsigned char expect[8] = {0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77};
    for (int i = 0; i < 8; ++i)
        CHECK_EQ(std::to_integer<unsigned char>(buf[8 + i]), expect[i]);
    CHECK_EQ(std::to_integer<unsigned char>(buf[28]), (unsigned char)'B');
}

// The claim in the header is that memcpy-based decode is safe on an arbitrarily
// aligned buffer. This is that claim, tested -- and under UBSan it is the test
// that would fire if the decoder ever grew a cast.
TEST(wire_decodes_from_any_alignment) {
    alignas(64) std::byte backing[kMsgSize + 16];
    const NewOrder in{1, 0xAABB'CCDD'EEFF'0011ull, 42, 777, 1000, Side::Bid, 12345};

    for (std::size_t off = 0; off < 16; ++off) {
        std::byte* p = backing + off;
        encode(in, std::span<std::byte>{p, kMsgSize});
        NewOrder out{};
        CHECK(decode(std::span<const std::byte>{p, kMsgSize}, out) == DecodeError::Ok);
        CHECK_EQ(out.id, in.id);
        CHECK_EQ(out.px, in.px);
        CHECK_EQ(out.qty, in.qty);
    }
}

TEST(wire_rejects_malformed_input) {
    std::byte buf[kMsgSize];
    NewOrder in{}; in.px = 1; in.qty = 1; in.side = Side::Bid;
    encode(in, buf);
    NewOrder out{};

    // Truncation is checked once, before any field is touched.
    for (std::size_t n = 0; n < kMsgSize; ++n)
        CHECK(decode(std::span<const std::byte>{buf, n}, out) == DecodeError::Truncated);

    std::byte bad[kMsgSize];
    std::memcpy(bad, buf, kMsgSize);
    put16(bad, 47);
    CHECK(decode(bad, out) == DecodeError::BadLength);

    std::memcpy(bad, buf, kMsgSize);
    put16(bad + 2, 9);
    CHECK(decode(bad, out) == DecodeError::BadType);

    std::memcpy(bad, buf, kMsgSize);
    bad[28] = std::byte{'X'};
    CHECK(decode(bad, out) == DecodeError::BadSide);   // not silently a Bid
}

TEST(wire_fuzz_never_reads_out_of_bounds) {
    // Random bytes into the decoder. Under ASan this proves the length check is
    // the only thing standing between a hostile packet and the order pool.
    std::mt19937 rng(0xBADC0DE);
    std::vector<std::byte> buf(kMsgSize);
    NewOrder out{};
    int accepted = 0;
    for (int i = 0; i < 200000; ++i) {
        for (auto& b : buf) b = std::byte(rng() & 0xFF);
        const std::size_t n = rng() % (kMsgSize + 1);
        if (decode(std::span<const std::byte>{buf.data(), n}, out) == DecodeError::Ok)
            ++accepted;
    }
    ++t::checks;   // no crash, no ASan report, is the assertion
    std::printf("       200k random buffers, %d passed validation\n", accepted);
}
