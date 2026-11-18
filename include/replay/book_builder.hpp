#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "engine/order_book.hpp"
#include "protocol/itch_messages.hpp"

// hft::replay::BookBuilder
//
// Rebuilds limit order books from a NASDAQ TotalView-ITCH 5.0 stream.
// Plug it into itch::for_each_message() as the handler.
//
// Routing: every ITCH message carries a 2-byte stock_locate, so a
// message reaches its symbol's book with one array index. Untracked
// symbols are a null entry and are skipped.
//
//   'A','F' add            -> OrderBook::add
//   'D'     delete         -> OrderBook::cancel
//   'X'     partial cancel -> OrderBook::reduce
//   'E','C' execution      -> OrderBook::execute
//   'U'     replace        -> OrderBook::replace (side carries over)
//
// Prices: ITCH prices are uint32 with 4 implied decimals. Each symbol
// has a `scale` = raw units per book tick (100 = cents for stocks >= $1,
// 1 = $0.0001 for sub-dollar stocks), chosen by the caller.
//
// Off-book orders: the dense price window can't hold every price (stub
// quotes at $0.01, prices that aren't a whole tick). Those orders are
// parked in a per-symbol hash map so later deletes/executes/replaces
// still find them, and they're counted by kind so the report shows how
// much the window missed. Using std::unordered_map here is deliberate:
// it's a rare, cold path, and it keeps the hot path free of special cases.
//
// Validation counters (per symbol):
//   exec_at_best / exec_at_front: for every 'E', was the executed order
//     at the best price on its side, and at the front of its queue? An
//     exchange with price-time priority fills the best price first and,
//     within a price, the oldest order first, so this checks the rebuilt
//     book against the exchange's own fills.
//   unknown_ref: delete/execute/replace for an order we don't have.
//   overfill: an execute/cancel for more shares than are resting.
//   crossing_events: adds/replaces that left the book locked or crossed.

namespace hft::replay {

struct SymbolSetup {
    uint16_t    locate = 0;
    std::string symbol;
    Price       anchor_ticks = 0;   // centre of the price window, in ticks
    uint32_t    scale = 100;        // raw ITCH price units per tick
    uint32_t    max_orders = 0;     // pool size for this book; 0 = builder default
};

struct SymbolStats {
    uint64_t adds = 0, deletes = 0, cancels = 0, executions = 0, replaces = 0;

    uint64_t exec_at_best = 0, exec_not_at_best = 0;
    uint64_t exec_at_front = 0, exec_not_at_front = 0;

    uint64_t off_book_far = 0;         // outside the window on the far side (harmless to top of book)
    uint64_t off_book_better = 0;      // outside the window on the better side (top of book may be wrong)
    uint64_t off_book_subpenny = 0;    // price not a whole tick at this symbol's scale
    uint64_t off_book_executions = 0;  // an off-book order traded, so the window missed live prices

    uint64_t unknown_ref = 0, overfill = 0, duplicate_id = 0, pool_full = 0, other_error = 0;
    uint64_t crossing_events = 0;
    uint32_t peak_book_orders = 0;

    uint64_t errors() const {
        return unknown_ref + overfill + duplicate_id + pool_full + other_error;
    }
};

struct SymbolBook {
    struct OffBookOrder {
        Side     side;
        uint32_t raw_price;
        Qty      qty;
    };

    SymbolSetup setup;
    std::unique_ptr<OrderBook> book;
    std::unordered_map<OrderId, OffBookOrder> off_book;
    SymbolStats stats;
};

class BookBuilder {
public:
    BookBuilder(const std::vector<SymbolSetup>& setups, uint32_t default_max_orders)
        : by_locate_(65536, nullptr) {
        for (const auto& su : setups) {
            auto sb = std::make_unique<SymbolBook>();
            sb->setup = su;
            sb->book = std::make_unique<OrderBook>(su.max_orders ? su.max_orders : default_max_orders,
                                                   su.anchor_ticks, CrossPolicy::Allow);
            by_locate_[su.locate] = sb.get();
            books_.push_back(std::move(sb));
        }
    }

    BookBuilder(const BookBuilder&) = delete;
    BookBuilder& operator=(const BookBuilder&) = delete;

    // ---- ITCH handlers, called by itch::for_each_message ----

    void on(const itch::AddOrderMsg& m) {
        if (SymbolBook* sb = route(m.stock_locate)) {
            ++sb->stats.adds;
            place(*sb, m.order_ref(), m.is_buy() ? Side::Bid : Side::Ask, m.raw_price(), m.share_count());
        }
    }

    void on(const itch::AddOrderMPIDMsg& m) {
        if (SymbolBook* sb = route(m.stock_locate)) {
            ++sb->stats.adds;
            place(*sb, m.order_ref(), m.is_buy() ? Side::Bid : Side::Ask, m.raw_price(), m.share_count());
        }
    }

    void on(const itch::OrderDeleteMsg& m) {
        SymbolBook* sb = route(m.stock_locate);
        if (!sb) return;
        ++sb->stats.deletes;
        const OrderId ref = m.order_ref();
        if (sb->book->cancel(ref) == Result::Ok) [[likely]] return;
        if (sb->off_book.erase(ref) == 0) ++sb->stats.unknown_ref;
    }

    void on(const itch::OrderCancelMsg& m) {
        SymbolBook* sb = route(m.stock_locate);
        if (!sb) return;
        ++sb->stats.cancels;
        reduce(*sb, m.order_ref(), m.shares_cancelled(), /*is_execution=*/false);
    }

    void on(const itch::OrderExecutedMsg& m) {
        SymbolBook* sb = route(m.stock_locate);
        if (!sb) return;
        ++sb->stats.executions;
        check_priority(*sb, m.order_ref());
        reduce(*sb, m.order_ref(), m.shares_executed(), /*is_execution=*/true);
    }

    // 'C' executes at a price other than the displayed one (e.g. in a
    // cross), so it's not used for the priority check.
    void on(const itch::OrderExecutedWithPriceMsg& m) {
        SymbolBook* sb = route(m.stock_locate);
        if (!sb) return;
        ++sb->stats.executions;
        reduce(*sb, m.order_ref(), m.shares_executed(), /*is_execution=*/true);
    }

    void on(const itch::OrderReplaceMsg& m) {
        SymbolBook* sb = route(m.stock_locate);
        if (!sb) return;
        ++sb->stats.replaces;
        const OrderId old_ref = m.original_order_ref();
        const OrderId new_ref = m.new_order_ref();
        const uint32_t raw = m.raw_price();
        const Qty qty = m.share_count();

        const OrderNode* n = sb->book->find(old_ref);
        if (!n) [[unlikely]] {
            auto it = sb->off_book.find(old_ref);
            if (it == sb->off_book.end()) { ++sb->stats.unknown_ref; return; }
            const Side side = it->second.side;
            sb->off_book.erase(it);
            place(*sb, new_ref, side, raw, qty);
            return;
        }
        const Side side = n->side;
        if (const auto t = to_ticks(*sb, raw)) [[likely]] {
            const Result r = sb->book->replace(old_ref, new_ref, *t, qty);
            if (r == Result::Ok) [[likely]] { note_crossing(*sb); return; }
            if (r != Result::OutOfRange) { count_error(*sb, r); return; }
        }
        // The new price can't live in the book: drop the old order, park the new one.
        sb->book->cancel(old_ref);
        place(*sb, new_ref, side, raw, qty);
    }

    // ---- Results ----

    const std::vector<std::unique_ptr<SymbolBook>>& books() const { return books_; }

    const SymbolBook* find(uint16_t locate) const { return by_locate_[locate]; }

private:
    SymbolBook* route(const uint8_t (&locate)[2]) const noexcept {
        return by_locate_[itch::be16(locate)];
    }

    static std::optional<Price> to_ticks(const SymbolBook& sb, uint32_t raw) noexcept {
        if (raw % sb.setup.scale != 0) [[unlikely]] return std::nullopt;
        return static_cast<Price>(raw / sb.setup.scale);
    }

    // Insert a new order: into the book if possible, otherwise off-book.
    void place(SymbolBook& sb, OrderId ref, Side side, uint32_t raw, Qty qty) {
        const auto t = to_ticks(sb, raw);
        if (t) [[likely]] {
            const Result r = sb.book->add(ref, side, *t, qty);
            if (r == Result::Ok) [[likely]] {
                const uint32_t live = sb.book->order_count();
                if (live > sb.stats.peak_book_orders) sb.stats.peak_book_orders = live;
                note_crossing(sb);
                return;
            }
            if (r != Result::OutOfRange) { count_error(sb, r); return; }
            const bool better = (side == Side::Bid) ? *t > sb.book->max_price()
                                                    : *t < sb.book->min_price();
            ++(better ? sb.stats.off_book_better : sb.stats.off_book_far);
        } else {
            ++sb.stats.off_book_subpenny;
        }
        if (!sb.off_book.emplace(ref, SymbolBook::OffBookOrder{side, raw, qty}).second)
            ++sb.stats.duplicate_id;
    }

    void reduce(SymbolBook& sb, OrderId ref, Qty shares, bool is_execution) {
        const Result r = sb.book->reduce(ref, shares);
        if (r == Result::Ok) [[likely]] return;
        if (r == Result::InvalidQty) { ++sb.stats.overfill; return; }
        auto it = sb.off_book.find(ref);
        if (it == sb.off_book.end()) { ++sb.stats.unknown_ref; return; }
        if (is_execution) ++sb.stats.off_book_executions;
        if (shares > it->second.qty)       ++sb.stats.overfill;
        else if (shares == it->second.qty) sb.off_book.erase(it);
        else                               it->second.qty -= shares;
    }

    void check_priority(SymbolBook& sb, OrderId ref) {
        const OrderNode* n = sb.book->find(ref);
        if (!n) return;   // off-book or unknown: counted in reduce()
        const Price p = sb.book->price_of(*n);
        const auto best = (n->side == Side::Bid) ? sb.book->best_bid() : sb.book->best_ask();
        ++((best && *best == p) ? sb.stats.exec_at_best : sb.stats.exec_not_at_best);
        ++((n->prev == kNil) ? sb.stats.exec_at_front : sb.stats.exec_not_at_front);
    }

    static void note_crossing(SymbolBook& sb) {
        const auto b = sb.book->best_bid();
        const auto a = sb.book->best_ask();
        if (b && a && *b >= *a) [[unlikely]] ++sb.stats.crossing_events;
    }

    static void count_error(SymbolBook& sb, Result r) {
        switch (r) {
            case Result::DuplicateId: ++sb.stats.duplicate_id; break;
            case Result::PoolFull:    ++sb.stats.pool_full;    break;
            case Result::UnknownId:   ++sb.stats.unknown_ref;  break;
            default:                  ++sb.stats.other_error;  break;
        }
    }

    std::vector<SymbolBook*> by_locate_;   // indexed by stock_locate; nullptr = untracked
    std::vector<std::unique_ptr<SymbolBook>> books_;
};

} // namespace hft::replay
