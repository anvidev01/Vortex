// vortex/book.hpp -- Phase 1 deliverable.
//
// A cache-aligned, contiguous order book. Two properties are the whole point:
//   * price -> level is arithmetic, not a search (no tree, no hash, no probe);
//   * best bid / best offer is two dependent L1 loads and two bit-scans.
//
// Nothing in this header is atomic and nothing is padded internally. One core
// owns a Book exclusively. The only object that crosses a core boundary is the
// published TopOfBook below, and it gets a full coherence stride to itself.
#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>

#include "vortex/platform.hpp"
#include "vortex/types.hpp"

namespace vtx {

// Exactly 16 bytes, so levels pack evenly into a cache line: four per 64 B
// line on x86-64, eight per 128 B line on Apple silicon. A book sweep costs
// one miss per four (or eight) ticks and the hardware streamer can follow it.
//
// AoS is correct *here* -- the match loop reads all four fields of one level
// together. Fields scanned independently across many orders (risk checks,
// mass cancel) belong in parallel arrays instead.
struct LevelAggregate {
    Qty           resting_qty;   // sum of open quantity at this tick
    std::uint32_t order_count;
    OrderRef      head;          // intrusive FIFO -> price-time priority
    OrderRef      tail;
};

static_assert(sizeof(LevelAggregate) == 16, "16 B is the packing contract");
static_assert(kCacheLine % sizeof(LevelAggregate) == 0,
              "levels must tile a cache line without straddling one");

// ─────────────────────────────────────────────────────────────────────────────
// One side of the book: a dense array of levels plus a two-tier occupancy
// bitmap. NLevels is the width of the price band held in memory; prices
// outside it are rejected at the edge, not stored.
template <Side S, std::uint32_t NLevels>
class BookSide {
    static_assert(NLevels % 64 == 0, "occupancy words must be full");
    static_assert(NLevels / 64 <= 64, "one summary word must cover every word");

public:
    static constexpr std::uint32_t kLevels = NLevels;
    static constexpr std::uint32_t kWords  = NLevels / 64;
    static constexpr Side          kSide   = S;

    [[gnu::always_inline]] LevelAggregate& level(std::uint32_t i) noexcept {
        return level_[i];
    }
    [[gnu::always_inline]] const LevelAggregate& level(std::uint32_t i) const noexcept {
        return level_[i];
    }

    [[gnu::always_inline]] void occupy(std::uint32_t i) noexcept {
        occ_[i >> 6] |= 1ull << (i & 63);
        summary_     |= 1ull << (i >> 6);
    }

    [[gnu::always_inline]] void vacate(std::uint32_t i) noexcept {
        const std::uint32_t w = i >> 6;
        if ((occ_[w] &= ~(1ull << (i & 63))) == 0) summary_ &= ~(1ull << w);
    }

    [[gnu::always_inline]] bool occupied(std::uint32_t i) const noexcept {
        return (occ_[i >> 6] >> (i & 63)) & 1ull;
    }

    [[gnu::always_inline]] bool empty() const noexcept { return summary_ == 0; }

    // Best price on this side, or kNoLevel. Two dependent L1 loads and two
    // bit-scans; no search and no data-dependent branch. `summary_` plus the
    // hot occupancy words are ~520 B total and stay L1-resident all session.
    [[gnu::always_inline]] std::uint32_t best() const noexcept {
        if (VTX_UNLIKELY(summary_ == 0)) return kNoLevel;
        if constexpr (S == Side::Bid) {          // highest occupied index wins
            const auto w = 63u - unsigned(std::countl_zero(summary_));
            return (w << 6) + 63u - unsigned(std::countl_zero(occ_[w]));
        } else {                                  // lowest occupied index wins
            const auto w = unsigned(std::countr_zero(summary_));
            return (w << 6) + unsigned(std::countr_zero(occ_[w]));
        }
    }

    // Bytes of hot working set. Hold this against the target core's L2 -- that
    // budget is the Phase 1 exit gate, and it is computed, not hoped for.
    static constexpr std::size_t footprint() noexcept {
        return sizeof(level_) + sizeof(occ_) + sizeof(summary_);
    }

    void clear() noexcept {
        level_.fill(LevelAggregate{0, 0, kNoRef, kNoRef});
        occ_.fill(0);
        summary_ = 0;
    }

private:
    alignas(kCacheLine) std::array<LevelAggregate, NLevels> level_{};
    alignas(kCacheLine) std::array<std::uint64_t, kWords>   occ_{};
    std::uint64_t                                          summary_{0};
};

// ─────────────────────────────────────────────────────────────────────────────
// Bid and Ask are deliberately NOT padded apart. One thread owns both, and
// padding what a single core owns only burns cache footprint and TLB reach.
// Padding is for lines two cores write -- this engine has exactly two.
template <std::uint32_t NLevels = 4096>
struct Book {
    BookSide<Side::Bid, NLevels> bid;
    BookSide<Side::Ask, NLevels> ask;
    Price base_px{0};            // tick index mapped to level 0

    [[gnu::always_inline]] bool in_band(Price px) const noexcept {
        return std::uint32_t(px - base_px) < NLevels;   // one unsigned compare
    }                                                    // catches both ends
    [[gnu::always_inline]] std::uint32_t level_index(Price px) const noexcept {
        return std::uint32_t(px - base_px);
    }
    [[gnu::always_inline]] Price price_at(std::uint32_t lvl) const noexcept {
        return base_px + Price(lvl);
    }

    static constexpr std::size_t footprint() noexcept {
        return BookSide<Side::Bid, NLevels>::footprint() * 2 + sizeof(Price);
    }
};

// ─────────────────────────────────────────────────────────────────────────────
// The published quote. The matching core writes it; market-data and risk cores
// read it. Alone on a coherence stride so a quote update never invalidates a
// line the engine is about to write, and so a reader's polling loads never
// steal exclusive ownership of anything the engine owns.
struct alignas(kCoherenceStride) TopOfBook {
    std::atomic<std::uint64_t> seq{0};   // seqlock version; odd = write in flight
    Price bid_px{0}, ask_px{0};
    Qty   bid_qty{0}, ask_qty{0};
};
// alignas rounds sizeof up to the alignment, so an array of these is padded for
// free -- no hand-written char pad[] to get wrong the next time a field lands.
static_assert(sizeof(TopOfBook) == kCoherenceStride, "one object, one stride");

}  // namespace vtx
