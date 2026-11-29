#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "protocol/itch_messages.hpp"
#include "replay/book_builder.hpp"

// hft::replay::MarketDataTap<Sink>
//
// An ITCH handler that wraps a BookBuilder and turns what happens to the
// rebuilt books into two row streams:
//
//   trades : one row per execution ('E', printable 'C') and per
//            non-displayed trade ('P') on a tracked symbol.
//   quotes : one row whenever a tracked book's top of book changes
//            (best bid, bid size, best ask or ask size).
//
// The aggressor side of an 'E'/'C' execution is known exactly: the
// resting order's side is in the rebuilt book, and the aggressor is the
// other side. That is ground truth for trade-classification analysis.
// 'P' trades get side ' ' (unknown): ITCH doesn't identify the aggressor.
//
// Every row carries `seq`, the 1-based index of the ITCH message that
// produced it. A trade and the quote change it causes share a seq, so
// "the quote in force just before trade k" is the last quote with
// seq < k. In q: aj[`sym`seq; update seq:seq-1 from trade; quote].
//
// Sink needs: void trade(const TradeRow&); void quote(const QuoteRow&);
// Keeping the sink a template parameter lets tests capture rows in memory
// and keeps k.h out of this header.

namespace hft::replay {

struct TradeRow {
    uint64_t time_ns;   // ITCH timestamp: nanoseconds since midnight
    uint16_t locate;
    double   price;
    int64_t  size;
    char     side;      // aggressor: 'B' buy, 'S' sell, ' ' unknown
    char     kind;      // 'E', 'C' or 'P'
    int64_t  match;     // ITCH match number
    int64_t  seq;
};

struct QuoteRow {
    uint64_t time_ns;
    uint16_t locate;
    double   bid;       // NaN when the side is empty (q float null 0n)
    int64_t  bsize;
    double   ask;
    int64_t  asize;
    int64_t  seq;
};

template <class Sink>
class MarketDataTap {
public:
    MarketDataTap(BookBuilder& books, Sink& sink) : b_(books), sink_(sink), last_(65536) {}

    void on_any(uint8_t) { ++seq_; }

    void on(const itch::AddOrderMsg& m)     { b_.on(m); after(m.stock_locate, m.timestamp_ns()); }
    void on(const itch::AddOrderMPIDMsg& m) { b_.on(m); after(m.stock_locate, m.timestamp_ns()); }
    void on(const itch::OrderDeleteMsg& m)  { b_.on(m); after(m.stock_locate, m.timestamp_ns()); }
    void on(const itch::OrderCancelMsg& m)  { b_.on(m); after(m.stock_locate, m.timestamp_ns()); }
    void on(const itch::OrderReplaceMsg& m) { b_.on(m); after(m.stock_locate, m.timestamp_ns()); }

    void on(const itch::OrderExecutedMsg& m) {
        // Read the resting order BEFORE the book applies the execution
        // (a full fill removes it).
        if (const SymbolBook* sb = b_.find(itch::be16(m.stock_locate))) {
            double price;
            Side resting;
            if (resting_order(*sb, m.order_ref(), price, resting))
                emit_trade(m.timestamp_ns(), sb->setup.locate, price, m.shares_executed(),
                           aggressor(resting), 'E', m.match_num());
        }
        b_.on(m);
        after(m.stock_locate, m.timestamp_ns());
    }

    // 'C': executed at a price other than the displayed one. Non-printable
    // executions update the book but aren't trades for volume purposes.
    void on(const itch::OrderExecutedWithPriceMsg& m) {
        if (m.is_printable()) {
            if (const SymbolBook* sb = b_.find(itch::be16(m.stock_locate))) {
                double displayed;
                Side resting;
                if (resting_order(*sb, m.order_ref(), displayed, resting))
                    emit_trade(m.timestamp_ns(), sb->setup.locate, m.raw_price() / 10000.0,
                               m.shares_executed(), aggressor(resting), 'C', m.match_num());
            }
        }
        b_.on(m);
        after(m.stock_locate, m.timestamp_ns());
    }

    void on(const itch::TradeMsg& m) {
        if (const SymbolBook* sb = b_.find(itch::be16(m.stock_locate)))
            emit_trade(m.timestamp_ns(), sb->setup.locate, m.raw_price() / 10000.0,
                       m.share_count(), ' ', 'P', m.match_num());
    }

    uint64_t messages() const { return seq_; }

private:
    static constexpr Price kNone = std::numeric_limits<Price>::min();
    struct Top {
        Price bid = kNone, ask = kNone;
        uint64_t bsize = 0, asize = 0;
        bool operator==(const Top&) const = default;
    };

    static char aggressor(Side resting) { return resting == Side::Bid ? 'S' : 'B'; }

    static double dollars(Price ticks, uint32_t scale) {
        return static_cast<double>(ticks) * scale / 10000.0;
    }

    static bool resting_order(const SymbolBook& sb, OrderId ref, double& price, Side& side) {
        if (const OrderNode* n = sb.book->find(ref)) {
            price = dollars(sb.book->price_of(*n), sb.setup.scale);
            side = n->side;
            return true;
        }
        auto it = sb.off_book.find(ref);
        if (it == sb.off_book.end()) return false;
        price = it->second.raw_price / 10000.0;
        side = it->second.side;
        return true;
    }

    void emit_trade(uint64_t t, uint16_t loc, double px, uint32_t size, char side, char kind,
                    uint64_t match) {
        sink_.trade(TradeRow{t, loc, px, static_cast<int64_t>(size), side, kind,
                             static_cast<int64_t>(match), static_cast<int64_t>(seq_)});
    }

    void after(const uint8_t (&loc)[2], uint64_t t) {
        const uint16_t locate = itch::be16(loc);
        const SymbolBook* sb = b_.find(locate);
        if (!sb) return;
        const OrderBook& bk = *sb->book;
        Top cur;
        if (const auto b = bk.best_bid()) { cur.bid = *b; cur.bsize = bk.level_qty(Side::Bid, *b); }
        if (const auto a = bk.best_ask()) { cur.ask = *a; cur.asize = bk.level_qty(Side::Ask, *a); }
        Top& prev = last_[locate];
        if (cur == prev) return;
        prev = cur;
        const double nan = std::numeric_limits<double>::quiet_NaN();
        sink_.quote(QuoteRow{t, locate,
                             cur.bid == kNone ? nan : dollars(cur.bid, sb->setup.scale),
                             static_cast<int64_t>(cur.bsize),
                             cur.ask == kNone ? nan : dollars(cur.ask, sb->setup.scale),
                             static_cast<int64_t>(cur.asize), static_cast<int64_t>(seq_)});
    }

    BookBuilder& b_;
    Sink& sink_;
    std::vector<Top> last_;   // last published top of book, by stock_locate
    uint64_t seq_ = 0;
};

} // namespace hft::replay
