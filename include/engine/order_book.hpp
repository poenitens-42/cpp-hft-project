#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>

#include "engine/level_bitmap.hpp"
#include "engine/order_map.hpp"
#include "engine/order_pool.hpp"
#include "engine/types.hpp"

// hft::BasicOrderBook<Levels>
//
// Price-time priority limit order book for one instrument. Prices are
// integer ticks. No heap allocation after construction.
//
// Layout
//   - Price levels: a dense array of `Levels` slots per side, indexed by
//     (price - base). base is fixed when the book is anchored (explicitly
//     in the constructor, or lazily at the first add, centred on that
//     price). Every price in [base, base + Levels) has its own slot, so
//     two different prices can never share a level. A price outside the
//     window is rejected with Result::OutOfRange; nothing is ever evicted.
//     65536 ES ticks = +/- 8192 points around the anchor, far wider than
//     any session (CME price limits stop ES well before that).
//   - Each level is an intrusive doubly linked FIFO of pool nodes:
//     O(1) append at the tail, O(1) unlink from anywhere, exact
//     arrival order preserved.
//   - Orders live in a fixed-capacity pool (OrderPool) with a free list.
//   - OrderId -> node via a flat open-addressing table (OrderMap), so
//     cancel / execute / reduce / replace need only the order id. That
//     is how ITCH delivers them ('D', 'E', 'X', 'U' carry no price).
//   - A two-level occupancy bitmap per side finds the next best level
//     with count-zeros instructions when the best level empties.
//
// Not a matching engine. By default (CrossPolicy::Reject) an add that
// would lock or cross the book is rejected with Result::WouldCross. For
// replaying an exchange feed, construct with CrossPolicy::Allow: the
// exchange already matched, and a feed can legitimately show a crossed
// book (e.g. during a halt), so the book records it instead of refusing.
//
// Single-threaded by design. Feed one book from one thread.

namespace hft {

template <std::size_t Levels = (std::size_t{1} << 16)>
class BasicOrderBook {
    static_assert(Levels <= (std::size_t{1} << 30), "level index must fit int32");

public:
    static constexpr std::size_t kLevels = Levels;
    // Hard limit on |price| so base/offset arithmetic can never overflow.
    static constexpr Price kMaxAbsPrice = Price{1} << 62;

    explicit BasicOrderBook(uint32_t max_orders, std::optional<Price> anchor = std::nullopt,
                            CrossPolicy cross = CrossPolicy::Reject)
        : pool_(max_orders), map_(max_orders), reject_cross_(cross == CrossPolicy::Reject) {
        for (auto& s : sides_) s.levels = std::make_unique<Level[]>(Levels);
        if (anchor) {
            if (!valid_price(*anchor)) throw std::invalid_argument("anchor price out of range");
            set_anchor(*anchor);
        }
    }

    BasicOrderBook(const BasicOrderBook&) = delete;
    BasicOrderBook& operator=(const BasicOrderBook&) = delete;

    // ------------------------------------------------------------
    // Mutations. Each either fully succeeds or changes nothing.
    // ------------------------------------------------------------

    // New order at the back of its price level's queue.
    // Check order: qty, range, cross, pool, duplicate id.
    Result add(OrderId id, Side side, Price price, Qty qty) noexcept {
        if (qty == 0) [[unlikely]] return Result::InvalidQty;
        if (!anchored_) [[unlikely]] {
            if (!valid_price(price)) return Result::OutOfRange;
            set_anchor(price);
        }
        const int32_t idx = to_index(price);
        if (idx < 0) [[unlikely]] return Result::OutOfRange;
        if (crosses(side, idx)) [[unlikely]] return Result::WouldCross;

        const uint32_t n = pool_.acquire();
        if (n == kNil) [[unlikely]] return Result::PoolFull;
        // Insert doubles as the duplicate check: one probe, not two.
        if (!map_.insert(id, n)) [[unlikely]] {
            pool_.release(n);
            return Result::DuplicateId;
        }
        OrderNode& o = pool_[n];
        o.id  = id;
        o.qty = qty;
        attach(n, side, idx);
        return Result::Ok;
    }

    // Remove the whole order (ITCH 'D').
    Result cancel(OrderId id) noexcept {
        const uint32_t n = map_.extract(id);
        if (n == kNil) [[unlikely]] return Result::UnknownId;
        detach(n);
        pool_.release(n);
        return Result::Ok;
    }

    // Take `by` shares off the order, keeping its queue position
    // (ITCH 'X' partial cancel, and 'E'/'C' executions). Reducing to
    // exactly zero removes the order. Reducing by more than the resting
    // qty is rejected: in a replay that means the book is out of sync.
    Result reduce(OrderId id, Qty by) noexcept {
        if (by == 0) [[unlikely]] return Result::InvalidQty;
        const uint32_t n = map_.find(id);
        if (n == kNil) [[unlikely]] return Result::UnknownId;
        OrderNode& o = pool_[n];
        if (by > o.qty) [[unlikely]] return Result::InvalidQty;
        if (by == o.qty) {
            map_.erase(id);
            detach(n);
            pool_.release(n);
            return Result::Ok;
        }
        o.qty -= by;
        sides_[si(o.side)].levels[o.level].total_qty -= by;
        return Result::Ok;
    }

    Result execute(OrderId id, Qty shares) noexcept { return reduce(id, shares); }

    // Change quantity in place. Standard exchange rule: a decrease keeps
    // queue priority, an increase sends the order to the back of the queue.
    Result amend(OrderId id, Qty new_qty) noexcept {
        if (new_qty == 0) [[unlikely]] return Result::InvalidQty;
        const uint32_t n = map_.find(id);
        if (n == kNil) [[unlikely]] return Result::UnknownId;
        OrderNode& o = pool_[n];
        Level& lvl = sides_[si(o.side)].levels[o.level];
        const bool loses_priority = new_qty > o.qty;
        lvl.total_qty = lvl.total_qty - o.qty + new_qty;
        o.qty = new_qty;
        if (loses_priority && lvl.tail != n) {
            unlink(lvl, n);
            push_back(lvl, n);
        }
        return Result::Ok;
    }

    // Cancel-replace (ITCH 'U'): same side, new id/price/qty, back of
    // the new level's queue. All checks run before any mutation, and
    // the node is reused, so this cannot fail halfway or hit PoolFull.
    Result replace(OrderId old_id, OrderId new_id, Price price, Qty qty) noexcept {
        if (qty == 0) [[unlikely]] return Result::InvalidQty;
        const uint32_t n = map_.find(old_id);
        if (n == kNil) [[unlikely]] return Result::UnknownId;
        const Side side = pool_[n].side;
        const int32_t idx = to_index(price);
        if (idx < 0) [[unlikely]] return Result::OutOfRange;
        if (crosses(side, idx)) [[unlikely]] return Result::WouldCross;
        if (new_id != old_id && map_.find(new_id) != kNil) [[unlikely]]
            return Result::DuplicateId;

        map_.erase(old_id);
        detach(n);
        map_.insert(new_id, n);
        OrderNode& o = pool_[n];
        o.id  = new_id;
        o.qty = qty;
        attach(n, side, idx);
        return Result::Ok;
    }

    // ------------------------------------------------------------
    // Queries
    // ------------------------------------------------------------

    std::optional<Price> best_bid() const noexcept { return best_price(Side::Bid); }
    std::optional<Price> best_ask() const noexcept { return best_price(Side::Ask); }

    std::optional<Price> spread() const noexcept {
        const auto b = best_bid();
        const auto a = best_ask();
        if (!b || !a) return std::nullopt;
        return *a - *b;
    }

    uint64_t level_qty(Side side, Price price) const noexcept {
        const int32_t idx = to_index(price);
        return idx < 0 ? 0 : sides_[si(side)].levels[idx].total_qty;
    }

    uint32_t level_orders(Side side, Price price) const noexcept {
        const int32_t idx = to_index(price);
        return idx < 0 ? 0 : sides_[si(side)].levels[idx].count;
    }

    // nullptr if the id is not live.
    const OrderNode* find(OrderId id) const noexcept {
        const uint32_t n = map_.find(id);
        return n == kNil ? nullptr : &pool_[n];
    }

    Price price_of(const OrderNode& o) const noexcept { return base_ + o.level; }

    // Visit orders at one level in queue (time-priority) order.
    template <class F>
    void for_each_order(Side side, Price price, F&& f) const {
        const int32_t idx = to_index(price);
        if (idx < 0) return;
        for (uint32_t n = sides_[si(side)].levels[idx].head; n != kNil; n = pool_[n].next)
            f(pool_[n]);
    }

    // Visit up to max_levels non-empty levels, best first:
    // f(Price price, uint64_t total_qty, uint32_t order_count).
    template <class F>
    void for_each_level(Side side, std::size_t max_levels, F&& f) const {
        const SideBook& s = sides_[si(side)];
        int64_t i = s.best;
        for (std::size_t k = 0; i >= 0 && k < max_levels; ++k) {
            const Level& l = s.levels[i];
            f(base_ + i, l.total_qty, l.count);
            i = (side == Side::Bid) ? s.bitmap.find_last_le(i - 1)
                                    : s.bitmap.find_first_ge(i + 1);
        }
    }

    uint32_t order_count() const noexcept { return pool_.live(); }
    uint32_t capacity() const noexcept    { return pool_.capacity(); }
    bool     anchored() const noexcept    { return anchored_; }
    Price    min_price() const noexcept   { return base_; }
    Price    max_price() const noexcept   { return base_ + static_cast<Price>(Levels) - 1; }

    struct Stats {
        uint64_t best_rescans = 0;   // times the best level emptied and was re-found
    };
    const Stats& stats() const noexcept { return stats_; }

private:
    // 24 bytes. total_qty is maintained incrementally so top-of-book
    // size is one load, not a walk over the queue.
    struct Level {
        uint64_t total_qty = 0;
        uint32_t head  = kNil;
        uint32_t tail  = kNil;
        uint32_t count = 0;
    };

    struct SideBook {
        std::unique_ptr<Level[]> levels;
        LevelBitmap<Levels>      bitmap;
        int64_t                  best = -1;   // level index, -1 = side empty
    };

    static constexpr std::size_t si(Side s) noexcept { return static_cast<std::size_t>(s); }

    static constexpr bool valid_price(Price p) noexcept {
        return p > -kMaxAbsPrice && p < kMaxAbsPrice;
    }

    void set_anchor(Price p) noexcept {
        base_ = p - static_cast<Price>(Levels / 2);
        anchored_ = true;
    }

    // Level index for a price, or -1 if outside the window.
    int32_t to_index(Price p) const noexcept {
        if (!valid_price(p)) [[unlikely]] return -1;
        const Price d = p - base_;
        return (d >= 0 && d < static_cast<Price>(Levels)) ? static_cast<int32_t>(d) : -1;
    }

    std::optional<Price> best_price(Side side) const noexcept {
        const int64_t b = sides_[si(side)].best;
        if (b < 0) return std::nullopt;
        return base_ + b;
    }

    // Lock or cross against the opposite side's best.
    bool crosses(Side side, int32_t idx) const noexcept {
        if (!reject_cross_) return false;
        if (side == Side::Bid) {
            const int64_t a = sides_[si(Side::Ask)].best;
            return a >= 0 && idx >= a;
        }
        const int64_t b = sides_[si(Side::Bid)].best;
        return b >= 0 && idx <= b;
    }

    void push_back(Level& lvl, uint32_t n) noexcept {
        OrderNode& o = pool_[n];
        o.prev = lvl.tail;
        o.next = kNil;
        if (lvl.tail != kNil) pool_[lvl.tail].next = n;
        else                  lvl.head = n;
        lvl.tail = n;
    }

    void unlink(Level& lvl, uint32_t n) noexcept {
        const OrderNode& o = pool_[n];
        if (o.prev != kNil) pool_[o.prev].next = o.next;
        else                lvl.head = o.next;
        if (o.next != kNil) pool_[o.next].prev = o.prev;
        else                lvl.tail = o.prev;
    }

    // Put a node (id/qty already set) at the back of level idx.
    void attach(uint32_t n, Side side, int32_t idx) noexcept {
        OrderNode& o = pool_[n];
        o.side  = side;
        o.level = idx;
        SideBook& s = sides_[si(side)];
        Level& lvl = s.levels[idx];
        if (lvl.count == 0) s.bitmap.set(static_cast<std::size_t>(idx));
        push_back(lvl, n);
        lvl.total_qty += o.qty;
        ++lvl.count;
        if (side == Side::Bid) {
            if (idx > s.best) s.best = idx;                  // -1 < any idx
        } else {
            if (s.best < 0 || idx < s.best) s.best = idx;
        }
    }

    // Take a node out of its level. Does not touch the map or the pool.
    void detach(uint32_t n) noexcept {
        const OrderNode& o = pool_[n];
        SideBook& s = sides_[si(o.side)];
        Level& lvl = s.levels[o.level];
        unlink(lvl, n);
        lvl.total_qty -= o.qty;
        if (--lvl.count == 0) {
            s.bitmap.clear(static_cast<std::size_t>(o.level));
            if (o.level == s.best) {
                ++stats_.best_rescans;
                s.best = (o.side == Side::Bid) ? s.bitmap.find_last_le(o.level - 1)
                                               : s.bitmap.find_first_ge(o.level + 1);
            }
        }
    }

    OrderPool pool_;
    OrderMap  map_;
    SideBook  sides_[2];
    Price     base_     = 0;
    bool      anchored_ = false;
    bool      reject_cross_;
    Stats     stats_;
};

using OrderBook = BasicOrderBook<>;

} // namespace hft
