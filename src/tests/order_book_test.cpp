// order_book_test.cpp
//
// 1. Scenario tests, including regressions for the old book's bugs
//    (FIFO broken after cancel, wraparound evicting live orders,
//    crossed book accepted, cancel needing price + side).
// 2. Brute-force checks of LevelBitmap and OrderMap against naive
//    implementations.
// 3. Differential fuzz: millions of random ops applied to both the book
//    and a slow, obviously correct reference model (std::map + std::list).
//    Every result code, best price and order count must match after every
//    op, and the full book (every level, every queue, every qty) is
//    compared periodically.
//
// CHECK aborts regardless of NDEBUG, so this can't silently pass in a
// Release build.

#include "engine/order_book.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <cstdlib>
#include <list>
#include <map>
#include <optional>
#include <random>
#include <unordered_map>
#include <vector>

using namespace hft;

static long g_checks = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "CHECK failed: %s\n  at %s:%d\n", #cond,        \
                         __FILE__, __LINE__);                                    \
            std::abort();                                                        \
        }                                                                        \
    } while (0)

static Price es(double px) { return to_ticks(px, kEsTickSize); }

template <class Book>
static std::vector<OrderId> queue_at(const Book& b, Side s, Price p) {
    std::vector<OrderId> v;
    b.for_each_order(s, p, [&](const OrderNode& o) { v.push_back(o.id); });
    return v;
}

using Ids = std::vector<OrderId>;

// ============================================================
// Scenario tests
// ============================================================

static void test_basic_best_prices() {
    OrderBook b(1024);
    CHECK(!b.best_bid() && !b.best_ask() && !b.spread());
    CHECK(b.add(1, Side::Bid, es(4500.00), 10) == Result::Ok);
    CHECK(b.add(2, Side::Bid, es(4500.25), 5) == Result::Ok);
    CHECK(b.add(3, Side::Ask, es(4500.75), 8) == Result::Ok);
    CHECK(b.add(4, Side::Ask, es(4501.00), 12) == Result::Ok);
    CHECK(*b.best_bid() == es(4500.25));
    CHECK(*b.best_ask() == es(4500.75));
    CHECK(*b.spread() == 2);
    CHECK(b.level_qty(Side::Bid, es(4500.25)) == 5);
    CHECK(b.order_count() == 4);
}

// Regression: the old PriceLevel reused the first free slot, so an order
// added after a cancel jumped ahead of older orders.
static void test_fifo_after_cancel() {
    OrderBook b(1024);
    const Price p = es(4500.00);
    for (OrderId id : {1, 2, 3}) CHECK(b.add(id, Side::Bid, p, 1) == Result::Ok);
    CHECK(b.cancel(1) == Result::Ok);
    CHECK(b.add(4, Side::Bid, p, 1) == Result::Ok);
    CHECK((queue_at(b, Side::Bid, p) == Ids{2, 3, 4}));

    // Cancel from the middle and the tail too.
    CHECK(b.cancel(3) == Result::Ok);
    CHECK((queue_at(b, Side::Bid, p) == Ids{2, 4}));
    CHECK(b.cancel(4) == Result::Ok);
    CHECK(b.add(5, Side::Bid, p, 1) == Result::Ok);
    CHECK((queue_at(b, Side::Bid, p) == Ids{2, 5}));
}

// Regression: the old circular array mapped prices 1024 ticks apart to
// the same slot and cleared it, silently deleting live orders.
static void test_far_prices_coexist() {
    OrderBook b(1024);
    const Price a = es(4500.00);
    const Price far = a + 1024;   // the old collision distance
    CHECK(b.add(10, Side::Bid, a, 5) == Result::Ok);
    CHECK(b.add(11, Side::Bid, far, 7) == Result::Ok);
    CHECK(b.level_qty(Side::Bid, a) == 5);
    CHECK(b.level_qty(Side::Bid, far) == 7);
    CHECK(*b.best_bid() == far);
    CHECK(b.cancel(11) == Result::Ok);
    CHECK(*b.best_bid() == a);
    CHECK(b.cancel(10) == Result::Ok);
    CHECK(!b.best_bid());
}

// Outside the window is an explicit reject that leaves the book untouched.
static void test_out_of_range_rejected() {
    BasicOrderBook<4096> b(64, Price{1000});
    CHECK(b.min_price() == 1000 - 2048);
    CHECK(b.max_price() == 1000 + 2047);
    CHECK(b.add(1, Side::Bid, b.min_price(), 1) == Result::Ok);
    CHECK(b.add(2, Side::Ask, b.max_price(), 1) == Result::Ok);
    CHECK(b.add(3, Side::Bid, b.min_price() - 1, 1) == Result::OutOfRange);
    CHECK(b.add(4, Side::Ask, b.max_price() + 1, 1) == Result::OutOfRange);
    CHECK(b.add(5, Side::Bid, Price{1} << 62, 1) == Result::OutOfRange);
    CHECK(b.add(6, Side::Bid, -(Price{1} << 62), 1) == Result::OutOfRange);
    CHECK(b.order_count() == 2);
    CHECK(*b.best_bid() == b.min_price());
    CHECK(*b.best_ask() == b.max_price());
    CHECK(b.replace(1, 7, b.max_price() + 5, 1) == Result::OutOfRange);
    CHECK(b.find(1) != nullptr);
}

static void test_lazy_anchor() {
    OrderBook b(16);
    CHECK(!b.anchored());
    const Price first = es(4500.00);
    CHECK(b.add(1, Side::Bid, first, 1) == Result::Ok);
    CHECK(b.anchored());
    CHECK(b.max_price() == first + 32767);
    CHECK(b.add(2, Side::Ask, first + 32767, 1) == Result::Ok);
    CHECK(b.add(3, Side::Ask, first + 32768, 1) == Result::OutOfRange);
    CHECK(b.add(4, Side::Bid, first - 32768, 1) == Result::Ok);
    CHECK(b.add(5, Side::Bid, first - 32769, 1) == Result::OutOfRange);

    OrderBook bad(16);
    CHECK(bad.add(1, Side::Bid, Price{1} << 62, 1) == Result::OutOfRange);
    CHECK(!bad.anchored());
}

// Regression: the old book accepted a crossed book and then reported
// spread() == -1, the same value it used for "empty".
static void test_crossing_rejected() {
    OrderBook b(64);
    CHECK(b.add(1, Side::Bid, es(4501.00), 5) == Result::Ok);
    CHECK(b.add(2, Side::Ask, es(4500.00), 5) == Result::WouldCross);
    CHECK(b.add(3, Side::Ask, es(4501.00), 5) == Result::WouldCross);   // locked
    CHECK(b.add(4, Side::Ask, es(4501.25), 5) == Result::Ok);
    CHECK(b.add(5, Side::Bid, es(4501.25), 5) == Result::WouldCross);
    CHECK(b.add(6, Side::Bid, es(4502.00), 5) == Result::WouldCross);
    CHECK(*b.spread() == 1);
    CHECK(b.order_count() == 2);
    CHECK(b.replace(1, 7, es(4501.25), 5) == Result::WouldCross);
    CHECK(b.find(1) != nullptr && b.find(7) == nullptr);
}

static void test_cross_policy_allow() {
    OrderBook b(64, std::nullopt, CrossPolicy::Allow);
    CHECK(b.add(1, Side::Bid, es(4501.00), 5) == Result::Ok);
    CHECK(b.add(2, Side::Ask, es(4500.00), 5) == Result::Ok);   // crossed: recorded
    CHECK(*b.best_bid() == es(4501.00) && *b.best_ask() == es(4500.00));
    CHECK(*b.spread() == -4);
    CHECK(b.add(3, Side::Ask, es(4499.00), 5) == Result::Ok);
    CHECK(*b.best_ask() == es(4499.00));
    CHECK(b.replace(1, 4, es(4498.00), 5) == Result::Ok);
    CHECK(*b.best_bid() == es(4498.00));
    CHECK(b.cancel(3) == Result::Ok && b.cancel(2) == Result::Ok);
    CHECK(!b.best_ask());
}

// Regression: cancel used to need price and side, which ITCH 'D' doesn't carry.
static void test_cancel_by_id() {
    OrderBook b(64);
    CHECK(b.add(42, Side::Ask, es(4510.00), 3) == Result::Ok);
    CHECK(b.cancel(42) == Result::Ok);
    CHECK(b.cancel(42) == Result::UnknownId);
    CHECK(b.cancel(999) == Result::UnknownId);
    CHECK(b.order_count() == 0 && !b.best_ask());
    CHECK(b.level_orders(Side::Ask, es(4510.00)) == 0);
}

static void test_duplicate_id_and_zero_qty() {
    OrderBook b(64);
    CHECK(b.add(1, Side::Bid, es(4500.00), 5) == Result::Ok);
    CHECK(b.add(1, Side::Bid, es(4499.00), 5) == Result::DuplicateId);
    CHECK(b.add(1, Side::Ask, es(4505.00), 5) == Result::DuplicateId);
    CHECK(b.add(2, Side::Bid, es(4500.00), 0) == Result::InvalidQty);
    CHECK(b.order_count() == 1);
    CHECK(b.level_qty(Side::Bid, es(4499.00)) == 0);
}

static void test_reduce_and_execute() {
    OrderBook b(64);
    const Price p = es(4500.00);
    CHECK(b.add(1, Side::Bid, p, 10) == Result::Ok);
    CHECK(b.add(2, Side::Bid, p, 4) == Result::Ok);
    CHECK(b.reduce(1, 3) == Result::Ok);
    CHECK(b.find(1)->qty == 7);
    CHECK(b.level_qty(Side::Bid, p) == 11);
    CHECK((queue_at(b, Side::Bid, p) == Ids{1, 2}));     // keeps priority
    CHECK(b.reduce(1, 8) == Result::InvalidQty);         // overfill: rejected, unchanged
    CHECK(b.find(1)->qty == 7);
    CHECK(b.reduce(1, 0) == Result::InvalidQty);
    CHECK(b.execute(1, 7) == Result::Ok);                // exact: removed
    CHECK(b.find(1) == nullptr);
    CHECK(b.level_qty(Side::Bid, p) == 4);
    CHECK(b.execute(1, 1) == Result::UnknownId);
}

static void test_amend_priority() {
    OrderBook b(64);
    const Price p = es(4500.00);
    for (OrderId id : {1, 2, 3}) CHECK(b.add(id, Side::Ask, p, 10) == Result::Ok);
    CHECK(b.amend(1, 6) == Result::Ok);                  // decrease keeps priority
    CHECK((queue_at(b, Side::Ask, p) == Ids{1, 2, 3}));
    CHECK(b.amend(1, 6) == Result::Ok);                  // same qty: no-op
    CHECK((queue_at(b, Side::Ask, p) == Ids{1, 2, 3}));
    CHECK(b.amend(1, 20) == Result::Ok);                 // increase loses it
    CHECK((queue_at(b, Side::Ask, p) == Ids{2, 3, 1}));
    CHECK(b.amend(1, 25) == Result::Ok);                 // already at tail
    CHECK((queue_at(b, Side::Ask, p) == Ids{2, 3, 1}));
    CHECK(b.level_qty(Side::Ask, p) == 45);
    CHECK(b.amend(1, 0) == Result::InvalidQty);
    CHECK(b.amend(9, 5) == Result::UnknownId);
}

static void test_replace() {
    OrderBook b(64);
    const Price p = es(4500.00), q = es(4499.75);
    CHECK(b.add(1, Side::Bid, p, 5) == Result::Ok);
    CHECK(b.add(2, Side::Bid, p, 5) == Result::Ok);
    CHECK(b.add(3, Side::Bid, q, 5) == Result::Ok);
    CHECK(b.replace(1, 10, q, 8) == Result::Ok);         // moves to back of q
    CHECK(b.find(1) == nullptr);
    CHECK(b.find(10)->side == Side::Bid);
    CHECK(b.price_of(*b.find(10)) == q);
    CHECK((queue_at(b, Side::Bid, p) == Ids{2}));
    CHECK((queue_at(b, Side::Bid, q) == Ids{3, 10}));
    CHECK(b.level_qty(Side::Bid, q) == 13);
    CHECK(b.replace(10, 2, q, 1) == Result::DuplicateId);
    CHECK(b.replace(10, 11, q, 0) == Result::InvalidQty);
    CHECK(b.replace(99, 11, q, 1) == Result::UnknownId);
    CHECK(b.replace(10, 10, p, 3) == Result::Ok);        // same id is allowed
    CHECK((queue_at(b, Side::Bid, p) == Ids{2, 10}));
    CHECK(b.order_count() == 3);
}

// Pool full when every node is in use; replace never needs a spare node.
static void test_pool_exhaustion_and_reuse() {
    OrderBook b(4);
    for (OrderId id = 1; id <= 4; ++id)
        CHECK(b.add(id, Side::Bid, es(4500.00) - static_cast<Price>(id), 1) == Result::Ok);
    CHECK(b.add(5, Side::Bid, es(4500.00), 1) == Result::PoolFull);
    CHECK(b.replace(4, 6, es(4400.00), 2) == Result::Ok);
    CHECK(b.cancel(2) == Result::Ok);
    CHECK(b.add(5, Side::Bid, es(4500.00), 1) == Result::Ok);
    CHECK(b.order_count() == 4);
}

// Best price must be re-found across gaps, including gaps wider than one
// bitmap word (64 levels) and one summary word (4096 levels).
static void test_best_rescan_across_gaps() {
    OrderBook b(64);
    const Price m = es(4500.00);
    const Price bids[] = {m, m - 1, m - 40, m - 64, m - 65, m - 700, m - 5000, m - 20000};
    OrderId id = 1;
    for (Price p : bids) CHECK(b.add(id++, Side::Bid, p, 1) == Result::Ok);
    for (std::size_t i = 0; i < std::size(bids); ++i) {
        CHECK(*b.best_bid() == bids[i]);
        CHECK(b.cancel(static_cast<OrderId>(i + 1)) == Result::Ok);
    }
    CHECK(!b.best_bid());

    const Price asks[] = {m + 1, m + 2, m + 63, m + 64, m + 128, m + 4095, m + 4096, m + 30000};
    const OrderId first_ask = id;
    for (Price p : asks) CHECK(b.add(id++, Side::Ask, p, 1) == Result::Ok);
    for (std::size_t i = 0; i < std::size(asks); ++i) {
        CHECK(*b.best_ask() == asks[i]);
        CHECK(b.cancel(first_ask + i) == Result::Ok);
    }
    CHECK(!b.best_ask());
}

// Negative prices (e.g. WTI crude, April 2020) must work: ticks are signed.
static void test_negative_prices() {
    OrderBook b(16);
    const Price bid = to_ticks(-37.63, 0.01);
    CHECK(bid == -3763);
    CHECK(b.add(1, Side::Bid, bid, 1) == Result::Ok);
    CHECK(b.add(2, Side::Ask, to_ticks(-37.00, 0.01), 1) == Result::Ok);
    CHECK(b.add(3, Side::Bid, to_ticks(-40.00, 0.01), 1) == Result::Ok);
    CHECK(*b.best_bid() == -3763);
    CHECK(*b.spread() == 63);
    CHECK(b.cancel(1) == Result::Ok);
    CHECK(*b.best_bid() == -4000);
}

static void test_depth_iteration() {
    OrderBook b(64);
    const Price m = es(4500.00);
    CHECK(b.add(1, Side::Bid, m, 3) == Result::Ok);
    CHECK(b.add(2, Side::Bid, m, 4) == Result::Ok);
    CHECK(b.add(3, Side::Bid, m - 3, 5) == Result::Ok);
    CHECK(b.add(4, Side::Bid, m - 200, 6) == Result::Ok);
    std::vector<std::pair<Price, uint64_t>> got;
    b.for_each_level(Side::Bid, 10, [&](Price p, uint64_t q, uint32_t) { got.push_back({p, q}); });
    CHECK((got == std::vector<std::pair<Price, uint64_t>>{{m, 7}, {m - 3, 5}, {m - 200, 6}}));
    got.clear();
    b.for_each_level(Side::Bid, 2, [&](Price p, uint64_t q, uint32_t) { got.push_back({p, q}); });
    CHECK(got.size() == 2);
}

// ============================================================
// Component brute-force tests
// ============================================================

static void test_level_bitmap_bruteforce() {
    constexpr std::size_t N = std::size_t{1} << 16;
    auto bm = std::make_unique<LevelBitmap<N>>();
    std::vector<bool> ref(N, false);
    std::mt19937_64 rng(7);

    auto naive_ge = [&](int64_t i) -> int64_t {
        for (int64_t k = std::max<int64_t>(i, 0); k < static_cast<int64_t>(N); ++k)
            if (ref[static_cast<std::size_t>(k)]) return k;
        return -1;
    };
    auto naive_le = [&](int64_t i) -> int64_t {
        for (int64_t k = std::min<int64_t>(i, N - 1); k >= 0; --k)
            if (ref[static_cast<std::size_t>(k)]) return k;
        return -1;
    };

    // Phases from very sparse to dense, so both the in-word path and the
    // summary-scan path get exercised.
    for (int density : {2, 20, 400, 5000}) {
        for (int step = 0; step < 4000; ++step) {
            const std::size_t i = rng() % N;
            if (static_cast<int>(rng() % 10000) < density) { bm->set(i); ref[i] = true; }
            else                                           { bm->clear(i); ref[i] = false; }
            const int64_t q = static_cast<int64_t>(rng() % (N + 2)) - 1;   // -1 .. N
            CHECK(bm->find_first_ge(q) == naive_ge(q));
            CHECK(bm->find_last_le(q) == naive_le(q));
            CHECK(bm->test(i) == ref[i]);
        }
    }
    // Edges.
    for (int64_t q : {int64_t{-5}, int64_t{0}, int64_t{63}, int64_t{64}, int64_t{4095},
                      int64_t{4096}, static_cast<int64_t>(N - 1), static_cast<int64_t>(N)}) {
        CHECK(bm->find_first_ge(q) == naive_ge(q));
        CHECK(bm->find_last_le(q) == naive_le(q));
    }
}

static void test_order_map_against_std() {
    constexpr uint32_t kMax = 5000;
    OrderMap m(kMax);
    std::unordered_map<OrderId, uint32_t> ref;
    std::mt19937_64 rng(11);
    OrderId seq = 1;

    for (int step = 0; step < 400000; ++step) {
        const int op = static_cast<int>(rng() % 3);
        // Mix of near-sequential ids (ITCH-like) and random 64-bit ids.
        OrderId k;
        if (rng() % 4 == 0) k = rng();
        else                k = (rng() % 2) ? seq++ : (seq > 50 ? seq - (rng() % 50) : 1);

        if (op == 0 && ref.size() < kMax) {
            const uint32_t v = static_cast<uint32_t>(rng() % 1000000);
            const bool inserted = m.insert(k, v);
            CHECK(inserted == (ref.count(k) == 0));
            if (inserted) ref[k] = v;
        } else if (op == 1) {
            const uint32_t got = m.extract(k);
            auto it = ref.find(k);
            CHECK(got == (it == ref.end() ? kNil : it->second));
            if (it != ref.end()) ref.erase(it);
        } else {
            auto it = ref.find(k);
            CHECK(m.find(k) == (it == ref.end() ? kNil : it->second));
        }
        CHECK(m.size() == ref.size());
    }
    for (auto& [k, v] : ref) CHECK(m.find(k) == v);

    // Small table kept near its max load, so clusters are long and every
    // delete has to shift entries back. Keys include ones built to share
    // a home slot.
    for (uint64_t seed = 0; seed < 50; ++seed) {
        std::mt19937_64 r2(seed);
        OrderMap small(8);   // 16 slots
        std::unordered_map<OrderId, uint32_t> sref;
        for (int step = 0; step < 4000; ++step) {
            const OrderId k = (r2() % 3 == 0) ? (r2() % 24) : (r2() % 24) << 60;
            if (r2() % 2 == 0 && sref.size() < 8) {
                const bool inserted = small.insert(k, static_cast<uint32_t>(step));
                CHECK(inserted == (sref.count(k) == 0));
                if (inserted) sref[k] = static_cast<uint32_t>(step);
            } else {
                auto it = sref.find(k);
                CHECK(small.extract(k) == (it == sref.end() ? kNil : it->second));
                if (it != sref.end()) sref.erase(it);
            }
            for (auto& [kk, vv] : sref) CHECK(small.find(kk) == vv);
        }
    }
}

// ============================================================
// Differential fuzz against a reference model
// ============================================================

struct RefBook {
    struct O { Side side; Price price; Qty qty; };
    Price lo, hi;
    uint32_t cap;
    bool allow_cross = false;
    std::unordered_map<OrderId, O> orders;
    std::map<Price, std::list<OrderId>> lv[2];

    static std::size_t si(Side s) { return static_cast<std::size_t>(s); }
    bool in_range(Price p) const { return p >= lo && p <= hi; }

    std::optional<Price> best(Side s) const {
        const auto& m = lv[si(s)];
        if (m.empty()) return std::nullopt;
        return s == Side::Bid ? m.rbegin()->first : m.begin()->first;
    }
    bool crosses(Side s, Price p) const {
        if (allow_cross) return false;
        if (s == Side::Bid) { auto a = best(Side::Ask); return a && p >= *a; }
        auto b = best(Side::Bid);
        return b && p <= *b;
    }
    void unlist(OrderId id, const O& o) {
        auto& m = lv[si(o.side)];
        auto it = m.find(o.price);
        it->second.remove(id);
        if (it->second.empty()) m.erase(it);
    }

    Result add(OrderId id, Side s, Price p, Qty q) {
        if (q == 0) return Result::InvalidQty;
        if (!in_range(p)) return Result::OutOfRange;
        if (crosses(s, p)) return Result::WouldCross;
        if (orders.size() >= cap) return Result::PoolFull;
        if (orders.count(id)) return Result::DuplicateId;
        orders[id] = {s, p, q};
        lv[si(s)][p].push_back(id);
        return Result::Ok;
    }
    Result cancel(OrderId id) {
        auto it = orders.find(id);
        if (it == orders.end()) return Result::UnknownId;
        unlist(id, it->second);
        orders.erase(it);
        return Result::Ok;
    }
    Result reduce(OrderId id, Qty by) {
        if (by == 0) return Result::InvalidQty;
        auto it = orders.find(id);
        if (it == orders.end()) return Result::UnknownId;
        if (by > it->second.qty) return Result::InvalidQty;
        if (by == it->second.qty) return cancel(id);
        it->second.qty -= by;
        return Result::Ok;
    }
    Result amend(OrderId id, Qty nq) {
        if (nq == 0) return Result::InvalidQty;
        auto it = orders.find(id);
        if (it == orders.end()) return Result::UnknownId;
        if (nq > it->second.qty) {
            auto& l = lv[si(it->second.side)][it->second.price];
            l.remove(id);
            l.push_back(id);
        }
        it->second.qty = nq;
        return Result::Ok;
    }
    Result replace(OrderId old_id, OrderId new_id, Price p, Qty q) {
        if (q == 0) return Result::InvalidQty;
        auto it = orders.find(old_id);
        if (it == orders.end()) return Result::UnknownId;
        const Side s = it->second.side;
        if (!in_range(p)) return Result::OutOfRange;
        if (crosses(s, p)) return Result::WouldCross;
        if (new_id != old_id && orders.count(new_id)) return Result::DuplicateId;
        cancel(old_id);
        orders[new_id] = {s, p, q};
        lv[si(s)][p].push_back(new_id);
        return Result::Ok;
    }
};

template <class Book>
static void full_compare(const Book& b, const RefBook& r) {
    CHECK(b.order_count() == r.orders.size());
    for (Side s : {Side::Bid, Side::Ask}) {
        // Levels, best first, must match exactly (no extra, none missing).
        std::vector<std::pair<Price, uint64_t>> got;
        b.for_each_level(s, SIZE_MAX, [&](Price p, uint64_t q, uint32_t c) {
            got.push_back({p, q});
            CHECK(c == r.lv[RefBook::si(s)].at(p).size());
        });
        std::vector<std::pair<Price, uint64_t>> want;
        auto add_level = [&](const std::pair<const Price, std::list<OrderId>>& kv) {
            uint64_t q = 0;
            for (OrderId id : kv.second) q += r.orders.at(id).qty;
            want.push_back({kv.first, q});
            // Queue order.
            const auto ids = queue_at(b, s, kv.first);
            CHECK((ids == Ids(kv.second.begin(), kv.second.end())));
        };
        const auto& m = r.lv[RefBook::si(s)];
        if (s == Side::Bid) for (auto it = m.rbegin(); it != m.rend(); ++it) add_level(*it);
        else                for (const auto& kv : m) add_level(kv);
        CHECK(got == want);
    }
    for (const auto& [id, o] : r.orders) {
        const OrderNode* n = b.find(id);
        CHECK(n != nullptr);
        CHECK(n->qty == o.qty && n->side == o.side && b.price_of(*n) == o.price);
    }
}

// sparse = prices spread over the whole window (exercises bitmap summary
// scans and long rescans); otherwise a dense band around a drifting mid.
template <std::size_t L>
static void fuzz(uint64_t seed, long ops, uint32_t cap, bool sparse,
                 CrossPolicy policy = CrossPolicy::Reject) {
    const Price anchor = 100000;
    auto book = std::make_unique<BasicOrderBook<L>>(cap, anchor, policy);
    RefBook ref{book->min_price(), book->max_price(), cap, policy == CrossPolicy::Allow, {}, {}};
    std::mt19937_64 rng(seed);
    auto U = [&](int64_t a, int64_t b) {   // inclusive
        return a + static_cast<int64_t>(rng() % static_cast<uint64_t>(b - a + 1));
    };

    std::vector<OrderId> live;
    OrderId next_id = 1;
    Price mid = anchor;
    const Price lo = ref.lo, hi = ref.hi;

    auto pick_live = [&]() -> std::optional<OrderId> {
        while (!live.empty()) {
            const std::size_t i = static_cast<std::size_t>(rng() % live.size());
            const OrderId id = live[i];
            if (ref.orders.count(id)) return id;
            live[i] = live.back();      // lazily prune dead ids
            live.pop_back();
        }
        return std::nullopt;
    };
    auto pick_id = [&]() -> OrderId {
        if (rng() % 10 != 0) if (auto id = pick_live()) return *id;
        return static_cast<OrderId>(U(1, static_cast<int64_t>(next_id) + 5));   // maybe dead/unknown
    };
    auto gen_price = [&](Side s) -> Price {
        if (sparse) {
            const Price c = lo + (hi - lo) / 2;
            return s == Side::Bid ? U(lo - 20, c) : U(c + 1, hi + 20);
        }
        const uint64_t r = rng() % 100;
        if (r < 2) return U(lo - 20, hi + 20);       // range edges / out of range
        const Price off = (r < 7) ? -U(0, 5) : U(1, 30);   // r<7: cross attempts
        return s == Side::Bid ? mid - off : mid + off;
    };

    long counts[5] = {};
    long ok = 0;
    for (long step = 0; step < ops; ++step) {
        if (!sparse && rng() % 50 == 0) mid = std::clamp<Price>(mid + U(-3, 3), lo + 40, hi - 40);
        const Side s = (rng() & 1) ? Side::Bid : Side::Ask;
        // Alternate fill and drain phases so depth swings between empty and
        // full: exercises PoolFull, empty-side paths and frequent rescans.
        const bool draining = (step / 4000) % 2 == 1;
        int r = static_cast<int>(rng() % 100);
        if (draining && r < 45) r = 45 + static_cast<int>(rng() % 35);   // adds -> cancels/reduces
        Result got, want;
        int kind;
        if (r < 45) {
            kind = 0;
            const OrderId id = (rng() % 50 == 0) ? pick_id() : next_id++;   // occasional dup
            const Price p = gen_price(s);
            const Qty q = static_cast<Qty>(rng() % 50 == 0 ? 0 : U(1, 100));
            got = book->add(id, s, p, q);
            want = ref.add(id, s, p, q);
            if (want == Result::Ok) live.push_back(id);
        } else if (r < 65) {
            kind = 1;
            const OrderId id = pick_id();
            got = book->cancel(id);
            want = ref.cancel(id);
        } else if (r < 80) {
            kind = 2;
            const OrderId id = pick_id();
            auto it = ref.orders.find(id);
            const Qty cur = it == ref.orders.end() ? 10 : it->second.qty;
            const Qty by = static_cast<Qty>(U(0, cur + 2));
            got = book->reduce(id, by);
            want = ref.reduce(id, by);
        } else if (r < 90) {
            kind = 3;
            const OrderId id = pick_id();
            const Qty nq = static_cast<Qty>(U(0, 150));
            got = book->amend(id, nq);
            want = ref.amend(id, nq);
        } else {
            kind = 4;
            const OrderId old_id = pick_id();
            const OrderId new_id = (rng() % 20 == 0) ? pick_id() : next_id++;
            auto it = ref.orders.find(old_id);
            const Side os = it == ref.orders.end() ? s : it->second.side;
            const Price p = gen_price(os);
            const Qty q = static_cast<Qty>(rng() % 50 == 0 ? 0 : U(1, 100));
            got = book->replace(old_id, new_id, p, q);
            want = ref.replace(old_id, new_id, p, q);
            if (want == Result::Ok) live.push_back(new_id);
        }
        ++counts[kind];
        if (got != want) {
            std::fprintf(stderr, "step %ld kind %d: book=%s ref=%s\n", step, kind,
                         to_string(got), to_string(want));
        }
        CHECK(got == want);
        ok += (got == Result::Ok);
        CHECK(book->best_bid() == ref.best(Side::Bid));
        CHECK(book->best_ask() == ref.best(Side::Ask));
        CHECK(book->order_count() == ref.orders.size());
        if (step % 2000 == 0) full_compare(*book, ref);
    }
    full_compare(*book, ref);
    std::printf("  fuzz<%zu> seed=%llu %s%s: %ld ops (%ld ok), add/cancel/reduce/amend/replace = "
                "%ld/%ld/%ld/%ld/%ld, final orders=%u, rescans=%llu\n",
                L, static_cast<unsigned long long>(seed), sparse ? "sparse" : "dense",
                policy == CrossPolicy::Allow ? " allow-cross" : "",
                ops, ok, counts[0], counts[1], counts[2], counts[3], counts[4],
                book->order_count(),
                static_cast<unsigned long long>(book->stats().best_rescans));
}

// ============================================================

int main(int argc, char** argv) {
    // Optional scale factor for the fuzz runs: ./order_book_test 10
    const long scale = argc > 1 ? std::max(1L, std::atol(argv[1])) : 1;

    struct { const char* name; void (*fn)(); } tests[] = {
        {"basic_best_prices", test_basic_best_prices},
        {"fifo_after_cancel", test_fifo_after_cancel},
        {"far_prices_coexist", test_far_prices_coexist},
        {"out_of_range_rejected", test_out_of_range_rejected},
        {"lazy_anchor", test_lazy_anchor},
        {"crossing_rejected", test_crossing_rejected},
        {"cross_policy_allow", test_cross_policy_allow},
        {"cancel_by_id", test_cancel_by_id},
        {"duplicate_id_and_zero_qty", test_duplicate_id_and_zero_qty},
        {"reduce_and_execute", test_reduce_and_execute},
        {"amend_priority", test_amend_priority},
        {"replace", test_replace},
        {"pool_exhaustion_and_reuse", test_pool_exhaustion_and_reuse},
        {"best_rescan_across_gaps", test_best_rescan_across_gaps},
        {"negative_prices", test_negative_prices},
        {"depth_iteration", test_depth_iteration},
        {"level_bitmap_bruteforce", test_level_bitmap_bruteforce},
        {"order_map_against_std", test_order_map_against_std},
    };
    for (auto& t : tests) {
        t.fn();
        std::printf("  PASS %s\n", t.name);
    }

    std::printf("Differential fuzz vs reference model:\n");
    for (uint64_t seed = 1; seed <= 3; ++seed) {
        fuzz<4096>(seed, 300000 * scale, 2000, false);      // dense, hits PoolFull
        fuzz<4096>(seed + 100, 100000 * scale, 600, true);  // sparse, small window
        fuzz<(1u << 16)>(seed + 200, 60000 * scale, 3000, true);  // sparse, full window
        fuzz<4096>(seed + 300, 200000 * scale, 2000, false, CrossPolicy::Allow);
    }

    std::printf("\nAll tests passed (%ld checks)\n", g_checks);
    return 0;
}
