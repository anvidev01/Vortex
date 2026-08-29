#include "harness.hpp"
#include "vortex/seqlock.hpp"
#include "vortex/book.hpp"

#include <atomic>
#include <thread>

using namespace vtx;

namespace {
struct Quote {
    Price bid_px, ask_px;
    Qty   bid_qty, ask_qty;
    std::uint64_t stamp;
    // The invariant a torn read would break: the spread is always 1 tick and
    // the quantities always mirror the price.
    bool consistent() const noexcept {
        return ask_px == bid_px + 1 && bid_qty == Qty(bid_px) * 10
            && ask_qty == Qty(ask_px) * 10 && stamp == std::uint64_t(bid_px) * 7;
    }
    static Quote make(Price p) noexcept {
        return Quote{p, p + 1, Qty(p) * 10, Qty(p + 1) * 10, std::uint64_t(p) * 7};
    }
};
}  // namespace

TEST(seqlock_round_trips) {
    Seqlock<Quote> s;
    Quote out{};
    CHECK(s.load(out));                       // reads the zero-initialised value
    s.store(Quote::make(100));
    CHECK(s.load(out));
    CHECK(out.consistent());
    CHECK_EQ(out.bid_px, 100);
    CHECK_EQ(s.version() & 1u, 0u);           // even between writes
}

// Two readers polling a writer that never stops. If the payload were plain
// fields instead of relaxed atomics this is where TSan would fire; if the
// fences were wrong this is where the invariant would break.
TEST(seqlock_readers_never_see_a_torn_quote) {
    Seqlock<Quote> s;
    s.store(Quote::make(1));

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> torn{0}, reads{0}, retries{0};

    auto reader = [&] {
        Quote q{};
        std::uint64_t r = 0, miss = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            if (s.load(q)) { if (!q.consistent()) torn.fetch_add(1); ++r; }
            else ++miss;
        }
        reads.fetch_add(r);
        retries.fetch_add(miss);
    };

    std::thread r1(reader), r2(reader);
    for (Price p = 1; p < Price(3'000'000 / t::kScale); ++p) s.store(Quote::make(p));
    stop.store(true, std::memory_order_relaxed);
    r1.join(); r2.join();

    CHECK_EQ(torn.load(), 0u);
    CHECK(reads.load() > 0);
    std::printf("       %llu consistent reads, %llu spin-budget misses\n",
                (unsigned long long)reads.load(),
                (unsigned long long)retries.load());
}
