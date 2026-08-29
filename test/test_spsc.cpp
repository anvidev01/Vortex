#include "harness.hpp"
#include "vortex/spsc.hpp"

#include <atomic>
#include <thread>
#include <vector>

using namespace vtx;

namespace {
// A payload with internal redundancy. If the consumer ever observes the index
// before the payload stores are visible -- i.e. if the release/acquire pair is
// wrong -- these three fields disagree. On x86-64 total store order hides that
// bug completely; on AArch64, which this machine is, it does not.
struct Msg {
    std::uint64_t seq;
    std::uint64_t inv;      // ~seq
    std::uint64_t sum;      // seq * 2654435761u
    static Msg make(std::uint64_t i) noexcept {
        return Msg{i, ~i, i * 2654435761ull};
    }
    bool consistent() const noexcept {
        return inv == ~seq && sum == seq * 2654435761ull;
    }
};
}  // namespace

using Ring = SpscRing<Msg, 1024>;

TEST(ring_fills_to_capacity_then_refuses) {
    auto q = std::make_unique<Ring>();
    for (std::size_t i = 0; i < Ring::kCapacity; ++i)
        CHECK(q->try_push(Msg::make(i)));
    CHECK_EQ(q->size_approx(), Ring::kCapacity);   // full capacity usable --
    CHECK(!q->try_push(Msg::make(999)));           // no "one slot wasted" tax

    Msg m{};
    for (std::size_t i = 0; i < Ring::kCapacity; ++i) {
        CHECK(q->try_pop(m));
        CHECK_EQ(m.seq, i);                        // strict FIFO
        CHECK(m.consistent());
    }
    CHECK(!q->try_pop(m));
    CHECK(q->empty_approx());
}

TEST(indices_wrap_without_a_modulo) {
    auto q = std::make_unique<Ring>();
    Msg m{};
    for (std::size_t i = 0; i < Ring::kCapacity * 37 + 5; ++i) {
        CHECK(q->try_push(Msg::make(i)));
        CHECK(q->try_pop(m));
        CHECK_EQ(m.seq, i);
    }
}

TEST(drain_respects_its_budget) {
    auto q = std::make_unique<Ring>();
    for (std::size_t i = 0; i < 100; ++i) CHECK(q->try_push(Msg::make(i)));

    std::size_t next = 0;
    const auto n = q->drain([&](const Msg& m) { CHECK_EQ(m.seq, next); ++next; }, 32);
    CHECK_EQ(n, 32u);
    CHECK_EQ(q->size_approx(), 68u);

    const auto rest = q->drain([&](const Msg& m) { CHECK_EQ(m.seq, next); ++next; }, 1000);
    CHECK_EQ(rest, 68u);
    CHECK(q->empty_approx());
}

// ── The Phase 3 exit gate, run natively on AArch64. ─────────────────────────
TEST(threaded_handoff_preserves_order_and_payload) {
    constexpr std::uint64_t kN = 4'000'000 / t::kScale;
    auto q = std::make_unique<Ring>();
    std::atomic<std::uint64_t> torn{0}, gaps{0};

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kN; ++i)
            while (!q->try_push(Msg::make(i))) cpu_relax();
    });

    std::uint64_t expect = 0;
    Msg m{};
    while (expect < kN) {
        if (!q->try_pop(m)) { cpu_relax(); continue; }
        if (!m.consistent())  torn.fetch_add(1, std::memory_order_relaxed);
        if (m.seq != expect)  gaps.fetch_add(1, std::memory_order_relaxed);
        ++expect;
    }
    producer.join();

    CHECK_EQ(torn.load(), 0u);      // no message observed half-written
    CHECK_EQ(gaps.load(), 0u);      // no reordering, no loss, no duplication
    CHECK_EQ(expect, kN);
    std::printf("       %llu messages handed off across cores\n",
                (unsigned long long)kN);
}

TEST(threaded_batched_drain_matches_single_pops) {
    constexpr std::uint64_t kN = 2'000'000 / t::kScale;
    auto q = std::make_unique<Ring>();
    std::atomic<std::uint64_t> bad{0};

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kN; ++i)
            while (!q->try_push(Msg::make(i))) cpu_relax();
    });

    std::uint64_t expect = 0;
    while (expect < kN) {
        const auto n = q->drain([&](const Msg& m) {
            if (m.seq != expect || !m.consistent())
                bad.fetch_add(1, std::memory_order_relaxed);
            ++expect;
        }, 256);
        if (n == 0) cpu_relax();
    }
    producer.join();
    CHECK_EQ(bad.load(), 0u);
    CHECK_EQ(expect, kN);
}
