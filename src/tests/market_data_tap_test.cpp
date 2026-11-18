// market_data_tap_test.cpp
//
// Hand-written ITCH sequence through MarketDataTap with an in-memory sink.
// Every expected trade and quote row is spelled out, so a reader can follow
// exactly what the tap emits and why.

#include "itch_encode.hpp"
#include "protocol/itch_parser.hpp"
#include "replay/market_data_tap.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace hft;
using namespace hft::replay;
using namespace itch_test;

static long g_checks = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        ++g_checks;                                                                       \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s\n  at %s:%d\n", #cond, __FILE__, __LINE__); \
            std::abort();                                                                 \
        }                                                                                 \
    } while (0)

struct CaptureSink {
    std::vector<TradeRow> trades;
    std::vector<QuoteRow> quotes;
    void trade(const TradeRow& t) { trades.push_back(t); }
    void quote(const QuoteRow& q) { quotes.push_back(q); }
};

// Messages with timestamps and match numbers set (the shared encoder leaves them 0).
static uint64_t g_t = 34'200'000'000'000ull;   // 09:30:00
static void ts(uint8_t (&f)[6]) { wbe(f, g_t += 1000, 6); }

static void add(Stream& s, uint16_t loc, OrderId ref, char bs, uint32_t raw, uint32_t qty) {
    itch::AddOrderMsg m{}; m.msg_type = 'A'; ts(m.timestamp);
    wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8);
    m.buy_sell_indicator = bs; wbe(m.shares, qty, 4); wbe(m.price, raw, 4);
    s.put(m);
}
static void exec(Stream& s, uint16_t loc, OrderId ref, uint32_t sh, uint64_t match) {
    itch::OrderExecutedMsg m{}; m.msg_type = 'E'; ts(m.timestamp);
    wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8);
    wbe(m.executed_shares, sh, 4); wbe(m.match_number, match, 8);
    s.put(m);
}
static void exec_px(Stream& s, uint16_t loc, OrderId ref, uint32_t sh, uint64_t match, uint32_t raw, char printable) {
    itch::OrderExecutedWithPriceMsg m{}; m.msg_type = 'C'; ts(m.timestamp);
    wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8);
    wbe(m.executed_shares, sh, 4); wbe(m.match_number, match, 8);
    m.printable = printable; wbe(m.execution_price, raw, 4);
    s.put(m);
}
static void trade(Stream& s, uint16_t loc, uint32_t raw, uint32_t sh, uint64_t match) {
    itch::TradeMsg m{}; m.msg_type = 'P'; ts(m.timestamp);
    wbe(m.stock_locate, loc, 2); m.buy_sell_indicator = 'B';
    wbe(m.shares, sh, 4); wbe(m.price, raw, 4); wbe(m.match_number, match, 8);
    s.put(m);
}
static void cancel(Stream& s, uint16_t loc, OrderId ref, uint32_t sh) {
    itch::OrderCancelMsg m{}; m.msg_type = 'X'; ts(m.timestamp);
    wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8); wbe(m.cancelled_shares, sh, 4);
    s.put(m);
}
static void del(Stream& s, uint16_t loc, OrderId ref) {
    itch::OrderDeleteMsg m{}; m.msg_type = 'D'; ts(m.timestamp);
    wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8);
    s.put(m);
}
static void repl(Stream& s, uint16_t loc, OrderId old_ref, OrderId new_ref, uint32_t raw, uint32_t qty) {
    itch::OrderReplaceMsg m{}; m.msg_type = 'U'; ts(m.timestamp);
    wbe(m.stock_locate, loc, 2); wbe(m.original_order_ref_number, old_ref, 8);
    wbe(m.new_order_ref_number, new_ref, 8); wbe(m.shares, qty, 4); wbe(m.price, raw, 4);
    s.put(m);
}

static bool same(double a, double b) { return (std::isnan(a) && std::isnan(b)) || std::fabs(a - b) < 1e-9; }

static void check_quote(const QuoteRow& q, int64_t seq, double bid, int64_t bsz, double ask, int64_t asz) {
    CHECK(q.seq == seq);
    CHECK(q.locate == 1);
    CHECK(same(q.bid, bid) && q.bsize == bsz);
    CHECK(same(q.ask, ask) && q.asize == asz);
}

static void check_trade(const TradeRow& t, int64_t seq, double px, int64_t sz, char side, char kind, int64_t match) {
    CHECK(t.seq == seq && t.locate == 1);
    CHECK(same(t.price, px) && t.size == sz);
    CHECK(t.side == side && t.kind == kind && t.match == match);
}

int main() {
    const double NaN = std::nan("");
    Stream s;
    put_directory(s, 1, "TST");                  // seq 1
    put_directory(s, 2, "OTHER");                // seq 2
    add(s, 1, 1, 'B', 1000000, 100);             // seq 3: bid 100.00 x100
    add(s, 1, 2, 'B', 1000000, 50);              // seq 4: bid 100.00 x150
    add(s, 1, 3, 'S', 1000500, 30);              // seq 5: ask 100.05 x30
    exec(s, 1, 1, 40, 9001);                     // seq 6: seller hits bid: trade 100.00 x40 'S'; bid x110
    exec_px(s, 1, 3, 30, 9002, 1000600, 'Y');    // seq 7: printable C at 100.06, buyer lifts ask; ask empty
    trade(s, 1, 1000200, 10, 9003);              // seq 8: hidden trade 100.02 x10, side unknown, no quote
    cancel(s, 1, 2, 20);                         // seq 9: bid x90 (60 + 30)
    add(s, 1, 5, 'S', 1001000, 25);              // seq 10: ask 100.10 x25
    exec_px(s, 1, 5, 5, 9004, 1001000, 'N');     // seq 11: non-printable: no trade row, ask x20
    del(s, 1, 1);                                // seq 12: bid x30
    repl(s, 1, 2, 4, 999900, 70);                // seq 13: bid 99.99 x70
    exec(s, 1, 4, 70, 9005);                     // seq 14: trade 99.99 x70 'S'; bid empty
    add(s, 2, 77, 'B', 500000, 10);              // seq 15: untracked symbol: nothing
    trade(s, 2, 500000, 10, 9006);               // seq 16: untracked: nothing
    exec(s, 1, 999, 1, 9007);                    // seq 17: unknown ref: no trade row

    std::vector<SymbolSetup> setups{{1, "TST", 10000, 100, 0}};
    BookBuilder books(setups, 1024);
    CaptureSink sink;
    MarketDataTap<CaptureSink> tap(books, sink);
    const auto fs = itch::for_each_message(s.buf.data(), s.buf.size(), tap);
    CHECK(fs.ended_cleanly && fs.total_messages == 17 && tap.messages() == 17);

    // ---- trades ----
    CHECK(sink.trades.size() == 4);
    check_trade(sink.trades[0], 6, 100.00, 40, 'S', 'E', 9001);
    check_trade(sink.trades[1], 7, 100.06, 30, 'B', 'C', 9002);
    check_trade(sink.trades[2], 8, 100.02, 10, ' ', 'P', 9003);
    check_trade(sink.trades[3], 14, 99.99, 70, 'S', 'E', 9005);
    for (const auto& t : sink.trades) CHECK(t.time_ns > 34'200'000'000'000ull);

    // ---- quotes ----
    CHECK(sink.quotes.size() == 11);
    check_quote(sink.quotes[0], 3, 100.00, 100, NaN, 0);
    check_quote(sink.quotes[1], 4, 100.00, 150, NaN, 0);
    check_quote(sink.quotes[2], 5, 100.00, 150, 100.05, 30);
    check_quote(sink.quotes[3], 6, 100.00, 110, 100.05, 30);
    check_quote(sink.quotes[4], 7, 100.00, 110, NaN, 0);
    check_quote(sink.quotes[5], 9, 100.00, 90, NaN, 0);
    check_quote(sink.quotes[6], 10, 100.00, 90, 100.10, 25);
    check_quote(sink.quotes[7], 11, 100.00, 90, 100.10, 20);
    check_quote(sink.quotes[8], 12, 100.00, 30, 100.10, 20);
    check_quote(sink.quotes[9], 13, 99.99, 70, 100.10, 20);
    check_quote(sink.quotes[10], 14, NaN, 0, 100.10, 20);

    // Quote times are the timestamps of the messages that caused them.
    for (std::size_t i = 1; i < sink.quotes.size(); ++i) CHECK(sink.quotes[i].time_ns > sink.quotes[i - 1].time_ns);

    // The book behind the tap agrees.
    const SymbolBook* sb = books.find(1);
    CHECK(sb->stats.errors() == 1);          // the one unknown ref at seq 17
    CHECK(sb->stats.unknown_ref == 1);
    CHECK(sb->book->order_count() == 1);     // ask 5 with 20 left

    std::printf("All market data tap tests passed (%ld checks)\n", g_checks);
    return 0;
}
