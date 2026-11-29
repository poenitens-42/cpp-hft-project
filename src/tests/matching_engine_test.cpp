#include "engine/Matching_engine.hpp"
#include <cassert>
#include <iostream>

// ============================================================
// matching_engine_test.cpp
//
// Same style as order_book_test.cpp: readable assertions, not a
// framework. Focused on the things that are actually easy to get
// wrong in a matching engine — partial fills, which maker gets hit
// first at a shared price, and the three order types' resting rules.
// ============================================================

using namespace hft;

void test_full_fill_no_rest() {
    std::cout << "\n--- test_full_fill_no_rest ---\n";
    LimitOrderBook book;
    MatchingEngine engine(book);

    book.add_order(1, 4500.00, 10, true); // resting bid, 10 @ 4500.00

    bool rested = true;
    auto trades = engine.submit(2, 4500.00, 10, false, OrderType::GTC, &rested);

    assert(trades.size() == 1);
    assert(trades[0].quantity == 10);
    assert(trades[0].maker_order_id == 1);
    assert(trades[0].taker_order_id == 2);
    assert(!rested);              // fully filled — nothing left to rest
    assert(book.bids.empty());    // maker fully consumed

    std::cout << "  trades=" << trades.size() << " qty=" << trades[0].quantity
               << " (expected 1 trade, qty 10)\n  PASSED\n";
}

void test_partial_fill_maker_remains() {
    std::cout << "\n--- test_partial_fill_maker_remains ---\n";
    LimitOrderBook book;
    MatchingEngine engine(book);

    book.add_order(10, 4500.00, 20, true); // resting bid, 20 @ 4500.00

    auto trades = engine.submit(11, 4500.00, 8, false, OrderType::GTC);

    assert(trades.size() == 1);
    assert(trades[0].quantity == 8);
    assert(book.best_bid_qty() == 12); // 20 - 8 left resting

    std::cout << "  remaining maker qty=" << book.best_bid_qty()
               << " (expected 12)\n  PASSED\n";
}

void test_taker_remainder_rests_as_gtc() {
    std::cout << "\n--- test_taker_remainder_rests_as_gtc ---\n";
    LimitOrderBook book;
    MatchingEngine engine(book);

    book.add_order(20, 4500.00, 5, true); // only 5 available to hit

    bool rested = false;
    auto trades = engine.submit(21, 4500.00, 12, false, OrderType::GTC, &rested);

    assert(trades.size() == 1 && trades[0].quantity == 5);
    assert(rested);
    assert(book.asks.best_qty() == 7); // 12 - 5 rests on the ask side

    std::cout << "  taker remainder resting on asks=" << book.asks.best_qty()
               << " (expected 7)\n  PASSED\n";
}

void test_price_time_priority_survives_slot_reuse() {
    std::cout << "\n--- test_price_time_priority_survives_slot_reuse ---\n";
    // This is exactly the scenario that breaks if matching reads array
    // index instead of Order::seq: cancel an early slot, let a NEWER
    // order reuse it, then confirm the OLDER remaining order still
    // gets hit first.
    LimitOrderBook book;
    MatchingEngine engine(book);

    book.add_order(30, 4500.00, 5, true); // seq 0 — arrives first
    book.add_order(31, 4500.00, 5, true); // seq 1
    book.add_order(32, 4500.00, 5, true); // seq 2 — arrives last

    book.cancel_order(31, 4500.00, true); // frees the slot order 31 was in

    book.add_order(33, 4500.00, 5, true); // seq 3 — reuses that freed slot,
                                            // but arrived AFTER 30 and 32

    // Time priority should now be: 30 (seq0), 32 (seq2), 33 (seq3)
    auto trades = engine.submit(99, 4500.00, 5, false, OrderType::GTC);
    assert(trades.size() == 1);
    assert(trades[0].maker_order_id == 30);

    trades = engine.submit(100, 4500.00, 5, false, OrderType::GTC);
    assert(trades[0].maker_order_id == 32);

    trades = engine.submit(101, 4500.00, 5, false, OrderType::GTC);
    assert(trades[0].maker_order_id == 33);

    std::cout << "  hit order: 30, then 32, then 33 (arrival order, not slot index)\n"
               << "  PASSED\n";
}

void test_ioc_drops_remainder() {
    std::cout << "\n--- test_ioc_drops_remainder ---\n";
    LimitOrderBook book;
    MatchingEngine engine(book);

    book.add_order(40, 4500.00, 5, true); // only 5 available

    bool rested = true;
    auto trades = engine.submit(41, 4500.00, 12, false, OrderType::IOC, &rested);

    assert(trades.size() == 1 && trades[0].quantity == 5);
    assert(!rested);           // IOC never rests
    assert(book.asks.empty()); // the unfilled 7 was dropped, not resting

    std::cout << "  filled=" << trades[0].quantity
               << ", asks empty=" << book.asks.empty() << " (expected 5, true)\n  PASSED\n";
}

void test_fok_kills_when_insufficient_liquidity() {
    std::cout << "\n--- test_fok_kills_when_insufficient_liquidity ---\n";
    LimitOrderBook book;
    MatchingEngine engine(book);

    book.add_order(50, 4500.00, 5, true); // only 5 available, order wants 10

    auto trades = engine.submit(51, 4500.00, 10, false, OrderType::FOK);

    assert(trades.empty());          // killed — no partial fill at all
    assert(book.bids.best_qty() == 5); // maker untouched
    assert(book.asks.empty());        // taker never rests either

    std::cout << "  trades=" << trades.size() << " maker untouched="
               << (book.bids.best_qty() == 5) << " (expected 0, true)\n  PASSED\n";
}

void test_fok_fills_when_liquidity_sufficient() {
    std::cout << "\n--- test_fok_fills_when_liquidity_sufficient ---\n";
    LimitOrderBook book;
    MatchingEngine engine(book);

    book.add_order(60, 4500.00, 6, true);
    book.add_order(61, 4500.00, 6, true); // 12 total across two makers

    auto trades = engine.submit(62, 4500.00, 10, false, OrderType::FOK);

    assert(!trades.empty());
    int32_t total = 0;
    for (auto& t : trades) total += t.quantity;
    assert(total == 10);
    assert(book.asks.empty()); // FOK never rests, even on success

    std::cout << "  total filled=" << total << " across " << trades.size()
               << " trades (expected 10)\n  PASSED\n";
}

void test_no_cross_just_rests() {
    std::cout << "\n--- test_no_cross_just_rests ---\n";
    LimitOrderBook book;
    MatchingEngine engine(book);

    book.add_order(70, 4499.00, 10, true); // best bid 4499.00

    // Ask at 4501.00 doesn't cross a 4499.00 bid — should just rest.
    auto trades = engine.submit(71, 4501.00, 10, false, OrderType::GTC);

    assert(trades.empty());
    assert(book.asks.best_price() == 4501.00);
    assert(book.bids.best_price() == 4499.00); // untouched

    std::cout << "  trades=" << trades.size() << ", resting ask="
               << book.asks.best_price() << " (expected 0, 4501.00)\n  PASSED\n";
}

int main() {
    std::cout << "========== Matching Engine Tests ==========\n";

    test_full_fill_no_rest();
    test_partial_fill_maker_remains();
    test_taker_remainder_rests_as_gtc();
    test_price_time_priority_survives_slot_reuse();
    test_ioc_drops_remainder();
    test_fok_kills_when_insufficient_liquidity();
    test_fok_fills_when_liquidity_sufficient();
    test_no_cross_just_rests();

    std::cout << "\n========== All tests passed ==========\n";
    return 0;
}
