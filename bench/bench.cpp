// bench/bench.cpp -- the numbers each phase gate is held against.
//
// Everything here is batched: individual operations are sub-nanosecond and the
// generic timer resolves to 1 ns, so timing one call measures the timer. The
// cross-core latency benchmark is the exception -- there the quantity being
// measured is large enough to sample directly, so it reports percentiles, which
// is the only honest way to characterise a handoff.
#include "vortex/book.hpp"
#include "vortex/platform.hpp"
#include "vortex/pool.hpp"
#include "vortex/seqlock.hpp"
#include "vortex/spsc.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#  include <pthread.h>
#endif

using namespace vtx;

template <class T>
[[gnu::always_inline]] inline void sink(const T& v) noexcept {
    asm volatile("" : : "r,m"(v) : "memory");
}

// Forces the compiler to assume memory changed. Without this, a const call on
// an unchanging object is loop-invariant and gets hoisted out of the timing
// loop entirely -- you then measure the loop, not the call.
[[gnu::always_inline]] inline void clobber() noexcept {
    asm volatile("" : : : "memory");
}

static double ns_per(std::uint64_t ticks, std::uint64_t iters) {
    const double hz = double(tsc_hz() ? tsc_hz() : 1'000'000'000ull);
    return (double(ticks) / hz * 1e9) / double(iters);
}

static void row(const char* name, double ns, const char* note = "") {
    std::printf("  %-38s %9.2f ns   %s\n", name, ns, note);
}

// Ask macOS for performance cores. Apple silicon has no affinity API, so this
// is a hint, not a pin -- on the Linux target this is sched_setaffinity onto an
// isolcpus core, which is a guarantee.
static void want_fast_core() {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

// ─── Phase 1 ────────────────────────────────────────────────────────────────
static void bench_book() {
    std::printf("\nPhase 1 -- book layout\n");
    auto book = std::make_unique<Book<4096>>();
    for (std::uint32_t i = 0; i < 4096; i += 7) {
        book->bid.occupy(i);
        book->bid.level(i) = LevelAggregate{100, 1, kNoRef, kNoRef};
    }

    constexpr std::uint64_t kN = 20'000'000;
    auto t0 = tsc();
    for (std::uint64_t i = 0; i < kN; ++i) { clobber(); auto b = book->bid.best(); sink(b); }
    auto t1 = tsc();
    row("best() -- BBO, bitmap resident", ns_per(t1 - t0, kN), "2 loads + 2 bit-scans");

    t0 = tsc();
    for (std::uint64_t i = 0; i < kN; ++i) {
        clobber(); auto l = book->level_index(Price(i & 4095)); sink(l);
    }
    t1 = tsc();
    row("level_index() -- price to slot", ns_per(t1 - t0, kN), "one subtraction");

    // Linear sweep: the pattern the hardware streamer was built for.
    constexpr std::uint64_t kSweeps = 40'000;
    t0 = tsc();
    for (std::uint64_t s = 0; s < kSweeps; ++s) {
        Qty acc = 0;
        for (std::uint32_t i = 0; i < 4096; ++i) acc += book->bid.level(i).resting_qty;
        sink(acc);
    }
    t1 = tsc();
    row("book sweep, per level", ns_per(t1 - t0, kSweeps * 4096), "contiguous, prefetchable");
    std::printf("  %-38s %9zu B\n", "hot working set (both sides)", Book<4096>::footprint());
}

// ─── Phase 2 ────────────────────────────────────────────────────────────────
struct Order { OrderId id; Price px; Qty qty; Side side; std::uint32_t pad; };

static void bench_pool() {
    std::printf("\nPhase 2 -- allocation\n");
    auto pool = std::make_unique<ObjectPool<Order, 65536>>();
    pool->prefault();

    constexpr std::uint64_t kN = 20'000'000;
    auto t0 = tsc();
    for (std::uint64_t i = 0; i < kN; ++i) {
        const auto r = pool->acquire(Order{i, 100, 10, Side::Bid, 0});
        sink(r);
        pool->release(r);
    }
    auto t1 = tsc();
    row("pool acquire + release (LIFO)", ns_per(t1 - t0, kN), "hottest slot reused");

    // The same workload through the allocator, for scale. The mean is not the
    // problem -- the distribution is -- but even the mean is instructive.
    constexpr std::uint64_t kM = 5'000'000;
    t0 = tsc();
    for (std::uint64_t i = 0; i < kM; ++i) {
        auto* p = new Order{i, 100, 10, Side::Bid, 0};
        sink(p);
        delete p;
    }
    t1 = tsc();
    row("new + delete, same object", ns_per(t1 - t0, kM), "mean only; tail is unbounded");
}

// ─── Phase 1 + 3: what false sharing actually costs on this machine ─────────
static void bench_false_sharing() {
    std::printf("\nPhase 1/3 -- false sharing, measured\n");
    constexpr std::uint64_t kN = 20'000'000;

    struct Together { std::atomic<std::uint64_t> a{0}, b{0}; };            // one line
    struct Apart {
        alignas(kCoherenceStride) std::atomic<std::uint64_t> a{0};
        alignas(kCoherenceStride) std::atomic<std::uint64_t> b{0};
    };

    auto run = [&](auto* s) {
        auto t0 = tsc();
        std::thread w([&] {
            want_fast_core();
            for (std::uint64_t i = 0; i < kN; ++i)
                s->b.fetch_add(1, std::memory_order_relaxed);
        });
        want_fast_core();
        for (std::uint64_t i = 0; i < kN; ++i)
            s->a.fetch_add(1, std::memory_order_relaxed);
        w.join();
        return ns_per(tsc() - t0, kN);
    };

    auto tog = std::make_unique<Together>();
    auto apt = std::make_unique<Apart>();
    const double shared = run(tog.get());
    const double padded = run(apt.get());
    row("two cores, counters sharing a line", shared, "RFO storm");
    row("two cores, one stride apart", padded, "independent lines");
    std::printf("  %-38s %9.1fx\n", "cost of the collision", shared / padded);
}

// ─── Phase 3 ────────────────────────────────────────────────────────────────
static void bench_spsc() {
    std::printf("\nPhase 3 -- cross-core handoff\n");
    using Ring = SpscRing<std::uint64_t, 4096>;
    auto up = std::make_unique<Ring>();
    auto down = std::make_unique<Ring>();

    // Throughput: producer saturating, consumer draining in batches.
    {
        constexpr std::uint64_t kN = 20'000'000;
        auto q = std::make_unique<Ring>();
        auto t0 = tsc();
        std::thread prod([&] {
            want_fast_core();
            for (std::uint64_t i = 0; i < kN; ++i)
                while (!q->try_push(i)) cpu_relax();
        });
        want_fast_core();
        std::uint64_t got = 0;
        while (got < kN) got += q->drain([](const std::uint64_t& v) { sink(v); }, 256);
        prod.join();
        row("streamed handoff, batched drain", ns_per(tsc() - t0, kN), "amortised coherence");
    }

    // Latency: ping-pong, sampled individually. This is the gate number.
    {
        constexpr std::uint64_t kWarm = 20'000, kN = 200'000;
        std::atomic<bool> go{false};
        std::thread echo([&] {
            want_fast_core();
            go.store(true, std::memory_order_release);
            std::uint64_t v;
            for (std::uint64_t i = 0; i < kWarm + kN; ++i) {
                while (!up->try_pop(v)) cpu_relax();
                while (!down->try_push(v)) cpu_relax();
            }
        });
        want_fast_core();
        while (!go.load(std::memory_order_acquire)) cpu_relax();

        std::vector<std::uint64_t> samples;
        samples.reserve(kN);
        std::uint64_t v;
        for (std::uint64_t i = 0; i < kWarm + kN; ++i) {
            const auto t0 = tsc();
            while (!up->try_push(i)) cpu_relax();
            while (!down->try_pop(v)) cpu_relax();
            const auto t1 = tsc();
            if (i >= kWarm) samples.push_back(t1 - t0);
        }
        echo.join();

        std::sort(samples.begin(), samples.end());
        const double hz = double(tsc_hz());
        auto pct = [&](double p) {
            return double(samples[std::size_t(p * double(samples.size() - 1))]) / hz * 1e9 / 2.0;
        };
        std::printf("  one-way handoff latency, %zu samples\n", samples.size());
        std::printf("    p50 %7.0f ns | p99 %7.0f ns | p99.9 %7.0f ns | max %7.0f ns\n",
                    pct(0.50), pct(0.99), pct(0.999),
                    double(samples.back()) / hz * 1e9 / 2.0);
        std::printf("    gate: p99.9 < 200 ns -- %s\n",
                    pct(0.999) < 200.0 ? "PASS" : "FAIL (unpinned dev box; retest on target)");
    }
}

static void bench_seqlock() {
    std::printf("\nPhase 3 -- quote publication\n");
    struct Quote { Price bid, ask; Qty bq, aq; };
    // Heap-allocated and escaped, or the whole object is provably dead and both
    // loops below vanish -- which is exactly what "0.00 ns" was telling us.
    auto sp = std::make_unique<Seqlock<Quote>>();
    auto& s = *sp;
    sink(sp.get());
    s.store(Quote{100, 101, 10, 10});

    constexpr std::uint64_t kN = 20'000'000;
    Quote out{};
    auto t0 = tsc();
    for (std::uint64_t i = 0; i < kN; ++i) { clobber(); (void)s.load(out); sink(out); }
    row("seqlock read, uncontended", ns_per(tsc() - t0, kN), "no writes, no line steal");

    t0 = tsc();
    for (std::uint64_t i = 0; i < kN; ++i) {
        s.store(Quote{Price(i), Price(i) + 1, 10, 10});
        clobber();
    }
    row("seqlock publish", ns_per(tsc() - t0, kN), "two stores + a fence");
    sink(sp.get());
}

int main() {
    want_fast_core();
    std::printf("vortex bench -- %s, cache line %zu B, stride %zu B, timer %.1f MHz\n",
#if defined(__aarch64__)
                "aarch64",
#else
                "x86-64",
#endif
                kCacheLine, kCoherenceStride, double(tsc_hz()) / 1e6);
    bench_book();
    bench_pool();
    bench_false_sharing();
    bench_spsc();
    bench_seqlock();
    std::printf("\nnote: dev box, no core isolation, no pinning. Tails here are\n"
                "      scheduler noise, not engine behaviour. Re-run on the tuned\n"
                "      Linux target before treating any p99 as real.\n");
    return 0;
}
