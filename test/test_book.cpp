#include "harness.hpp"
#include "vortex/book.hpp"

#include <random>
#include <set>

using namespace vtx;

using Bid = BookSide<Side::Bid, 4096>;
using Ask = BookSide<Side::Ask, 4096>;

// ── Phase 1 layout contract. These are the asserts the exit gate rests on. ──
TEST(layout_contract) {
    CHECK_EQ(sizeof(LevelAggregate), 16u);
    CHECK_EQ(sizeof(TopOfBook), kCoherenceStride);
    CHECK_EQ(alignof(TopOfBook), kCoherenceStride);
    CHECK(kCacheLine % sizeof(LevelAggregate) == 0);

    // Levels per line is a platform fact, not a constant: 4 on x86-64, 8 on
    // Apple silicon. The book sweep cost per line follows from it.
    CHECK_EQ(kCacheLine / sizeof(LevelAggregate), kCacheLine == 128 ? 8u : 4u);

    // Working-set budget. 4096 levels/side plus bitmaps must leave room in L2
    // for the order pool alongside it.
    CHECK(Bid::footprint() <= 66u * 1024u);
    CHECK((Book<4096>::footprint()) <= 132u * 1024u);
    std::printf("       book footprint = %zu B (%zu B/side)\n",
                Book<4096>::footprint(), Bid::footprint());
}

TEST(empty_side_reports_no_level) {
    Bid b; Ask a;
    CHECK(b.empty());
    CHECK_EQ(b.best(), kNoLevel);
    CHECK_EQ(a.best(), kNoLevel);
}

TEST(single_level_every_index) {
    // Exhaustive: every one of the 4096 indices, both sides. Catches the
    // word/bit split, the summary bit, and the clz/ctz direction in one pass.
    Bid b; Ask a;
    for (std::uint32_t i = 0; i < Bid::kLevels; ++i) {
        b.occupy(i); a.occupy(i);
        CHECK_EQ(b.best(), i);
        CHECK_EQ(a.best(), i);
        CHECK(b.occupied(i));
        b.vacate(i); a.vacate(i);
        CHECK(b.empty());
        CHECK(a.empty());
    }
}

TEST(cross_word_boundary) {
    Bid b; Ask a;
    for (auto i : {63u, 64u}) { b.occupy(i); a.occupy(i); }
    CHECK_EQ(b.best(), 64u);   // bid takes the highest
    CHECK_EQ(a.best(), 63u);   // ask takes the lowest
    b.vacate(64u); a.vacate(63u);
    CHECK_EQ(b.best(), 63u);
    CHECK_EQ(a.best(), 64u);
}

TEST(summary_bit_clears_only_when_word_empties) {
    Bid b;
    b.occupy(128); b.occupy(150);      // both in word 2
    b.vacate(150);
    CHECK_EQ(b.best(), 128u);          // summary bit must still be set
    b.vacate(128);
    CHECK(b.empty());                  // and now cleared
    CHECK_EQ(b.best(), kNoLevel);
}

// ── Differential test against a std::set model. The set is the specification;
//    the bitmap is the optimisation. They must never disagree. ──
TEST(differential_against_ordered_set) {
    Bid bid; Ask ask;
    std::set<std::uint32_t> model;
    std::mt19937 rng(0xC0FFEE);
    std::uniform_int_distribution<std::uint32_t> pick(0, Bid::kLevels - 1);

    for (int step = 0; step < 200000; ++step) {
        const auto i = pick(rng);
        if (model.count(i)) { model.erase(i); bid.vacate(i); ask.vacate(i); }
        else                { model.insert(i); bid.occupy(i); ask.occupy(i); }

        if (model.empty()) {
            CHECK_EQ(bid.best(), kNoLevel);
            CHECK_EQ(ask.best(), kNoLevel);
        } else {
            CHECK_EQ(bid.best(), *model.rbegin());
            CHECK_EQ(ask.best(), *model.begin());
        }
    }
}

TEST(price_band_mapping) {
    Book<4096> book;
    book.base_px = -2048;                       // band straddling zero

    CHECK(book.in_band(-2048));
    CHECK(book.in_band(2047));
    CHECK(!book.in_band(-2049));                // one unsigned compare catches
    CHECK(!book.in_band(2048));                 // both ends of the band

    CHECK_EQ(book.level_index(-2048), 0u);
    CHECK_EQ(book.level_index(0), 2048u);
    CHECK_EQ(book.price_at(2048), 0);
    for (Price p = -2048; p < 2048; p += 37)
        CHECK_EQ(book.price_at(book.level_index(p)), p);
}
