#include "harness.hpp"
#include "vortex/pool.hpp"

#include <memory>
#include <random>
#include <vector>
#include <set>

using namespace vtx;

namespace {
int g_ctors = 0, g_dtors = 0;
struct Tracked {
    int v;
    explicit Tracked(int x = 0) : v(x) { ++g_ctors; }
    ~Tracked() { ++g_dtors; }
    Tracked(const Tracked& o) : v(o.v) { ++g_ctors; }
};
struct Order { OrderId id; Price px; Qty qty; Side side; };
}  // namespace

using Pool = ObjectPool<Order, 1024>;

TEST(pool_exhaustion_is_a_defined_answer) {
    auto p = std::make_unique<Pool>();
    std::set<OrderRef> seen;
    for (std::uint32_t i = 0; i < Pool::kCap; ++i) {
        const auto r = p->acquire(Order{i, Price(i), 10, Side::Bid});
        CHECK(r != Pool::kNull);
        CHECK(seen.insert(r).second);          // every slot handed out once
    }
    CHECK_EQ(p->live(), Pool::kCap);
    CHECK_EQ(p->headroom(), 0u);
    CHECK_EQ(p->acquire(Order{}), Pool::kNull);   // rejects, does not allocate
    CHECK_EQ(p->live(), Pool::kCap);              // and does not corrupt state
}

TEST(freelist_is_lifo_for_cache_temperature) {
    auto p = std::make_unique<Pool>();
    const auto a = p->acquire(Order{1, 1, 1, Side::Bid});
    const auto b = p->acquire(Order{2, 2, 2, Side::Bid});
    p->release(b);
    CHECK_EQ(p->acquire(Order{3, 3, 3, Side::Bid}), b);   // hottest slot first
    p->release(a);
    CHECK_EQ(p->acquire(Order{4, 4, 4, Side::Bid}), a);
}

TEST(stale_handle_fails_instead_of_aliasing) {
    auto p = std::make_unique<Pool>();
    const auto r = p->acquire(Order{42, 100, 5, Side::Ask});
    const auto h = p->handle(r);

    CHECK(p->resolve(h) != nullptr);
    CHECK_EQ(p->resolve(h)->id, 42u);

    p->release(r);
    CHECK(p->resolve(h) == nullptr);            // freed: generation is now even

    const auto r2 = p->acquire(Order{99, 100, 5, Side::Ask});
    CHECK_EQ(r2, r);                            // same slot reused (LIFO)
    CHECK(p->resolve(h) == nullptr);            // old handle STILL fails --
    CHECK(p->resolve(p->handle(r2)) != nullptr);// this is the whole point
    CHECK_EQ(p->resolve(p->handle(r2))->id, 99u);
}

TEST(resolve_rejects_garbage) {
    auto p = std::make_unique<Pool>();
    CHECK(p->resolve(kNoHandle) == nullptr);
    CHECK(p->resolve(Handle{(std::uint64_t(1) << 32) | 99999}) == nullptr);  // OOB
    CHECK(p->resolve(Handle{0}) == nullptr);    // slot 0, generation 0 = free
}

TEST(objects_are_constructed_and_destroyed_exactly_once) {
    g_ctors = g_dtors = 0;
    {
        auto p = std::make_unique<ObjectPool<Tracked, 64>>();
        CHECK_EQ(g_ctors, 0);                   // storage reserved, nothing built
        std::vector<OrderRef> refs;
        for (int i = 0; i < 40; ++i) refs.push_back(p->acquire(i));
        CHECK_EQ(g_ctors, 40);
        for (int i = 0; i < 15; ++i) { p->release(refs[i]); }
        CHECK_EQ(g_dtors, 15);
        CHECK_EQ(p->live(), 25u);
    }                                            // 25 still live at destruction
    CHECK_EQ(g_dtors, 40);                       // pool dtor cleans them up
    CHECK_EQ(g_ctors, g_dtors);
}

TEST(churn_conserves_slots) {
    auto p = std::make_unique<Pool>();
    std::vector<OrderRef> live;
    std::mt19937 rng(7);
    for (int step = 0; step < 100000; ++step) {
        if (live.empty() || (rng() & 1)) {
            const auto r = p->acquire(Order{OrderId(step), 0, 1, Side::Bid});
            if (r != Pool::kNull) live.push_back(r);
        } else {
            const auto i = rng() % live.size();
            p->release(live[i]);
            live[i] = live.back();
            live.pop_back();
        }
        CHECK_EQ(p->live(), std::uint32_t(live.size()));
    }
    for (auto r : live) p->release(r);
    CHECK_EQ(p->live(), 0u);
    CHECK_EQ(p->headroom(), Pool::kCap);         // no slots lost to churn
}
