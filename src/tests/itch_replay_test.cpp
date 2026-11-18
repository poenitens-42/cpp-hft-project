// itch_replay_test.cpp
//
// End-to-end test of ITCH -> BookBuilder without a real data file.
//
// A generator drives a simple reference model (std::map + std::list per
// symbol) and encodes every action as real ITCH 5.0 wire bytes: 2-byte
// big-endian length prefix + message. It covers adds (A and F), deletes,
// partial cancels, executions (E from the front of the best level and
// from random orders, plus C), replaces (in and out of the price window),
// stub quotes outside the window, sub-penny prices, crossed books, trade
// messages, unknown message types, and an untracked symbol.
//
// The stream is replayed through itch::for_each_message + BookBuilder,
// then every order, every queue, both best prices and every counter in
// SymbolStats must equal what the model predicts.

#include "protocol/itch_parser.hpp"
#include "replay/book_builder.hpp"
#include "itch_encode.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <optional>
#include <map>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

using namespace hft;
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

// ------------------------------------------------------------
// Reference model
// ------------------------------------------------------------
struct MSym {
    struct O { Side side; uint32_t raw; uint32_t qty; };
    uint16_t locate;
    std::string name;
    uint32_t mid_raw, scale;
    bool tracked;
    Price anchor, lo, hi;   // window in ticks
    std::unordered_map<OrderId, O> orders;
    std::map<uint32_t, std::list<OrderId>> lv[2];
    std::vector<OrderId> live;   // for random picks (lazily pruned)
    replay::SymbolStats exp;
    uint32_t in_book = 0;

    MSym(uint16_t l, std::string n, uint32_t mid, bool tr)
        : locate(l), name(std::move(n)), mid_raw(mid), scale(mid >= 10000 ? 100 : 1), tracked(tr) {
        anchor = static_cast<Price>(mid_raw / scale);
        lo = anchor - 32768;
        hi = anchor + 32767;
    }
    static std::size_t si(Side s) { return static_cast<std::size_t>(s); }
    bool representable(uint32_t raw) const { return raw % scale == 0; }
    bool in_window(uint32_t raw) const {
        if (!representable(raw)) return false;
        const Price t = raw / scale;
        return t >= lo && t <= hi;
    }
    std::optional<uint32_t> best(Side s) const {   // best price among orders that are in the book
        const auto& m = lv[si(s)];
        if (s == Side::Bid) { for (auto it = m.rbegin(); it != m.rend(); ++it) if (in_window(it->first)) return it->first; }
        else                { for (auto it = m.begin(); it != m.end(); ++it)  if (in_window(it->first)) return it->first; }
        return std::nullopt;
    }
    void note_crossing() {
        auto b = best(Side::Bid), a = best(Side::Ask);
        if (b && a && *b >= *a) ++exp.crossing_events;
    }
    void insert(OrderId ref, Side s, uint32_t raw, uint32_t qty) {   // mirrors BookBuilder::place
        orders[ref] = {s, raw, qty};
        lv[si(s)][raw].push_back(ref);
        live.push_back(ref);
        if (in_window(raw)) {
            ++in_book;
            if (in_book > exp.peak_book_orders) exp.peak_book_orders = in_book;
            note_crossing();
        } else if (!representable(raw)) {
            ++exp.off_book_subpenny;
        } else {
            const Price t = raw / scale;
            const bool better = (s == Side::Bid) ? t > hi : t < lo;
            ++(better ? exp.off_book_better : exp.off_book_far);
        }
    }
    void remove(OrderId ref) {
        auto it = orders.find(ref);
        auto& m = lv[si(it->second.side)];
        auto lit = m.find(it->second.raw);
        lit->second.remove(ref);
        if (lit->second.empty()) m.erase(lit);
        if (in_window(it->second.raw)) --in_book;
        orders.erase(it);
    }
    void reduce(OrderId ref, uint32_t sh) {
        auto& o = orders.at(ref);
        if (sh == o.qty) remove(ref); else o.qty -= sh;
    }
    std::optional<OrderId> pick(std::mt19937_64& rng) {
        while (!live.empty()) {
            const std::size_t i = rng() % live.size();
            const OrderId id = live[i];
            if (orders.count(id)) return id;
            live[i] = live.back(); live.pop_back();
        }
        return std::nullopt;
    }
};

// ------------------------------------------------------------

static void run(uint64_t seed, long steps, const char* write_path = nullptr) {
    std::mt19937_64 rng(seed);
    auto U = [&](int64_t a, int64_t b) { return a + static_cast<int64_t>(rng() % static_cast<uint64_t>(b - a + 1)); };

    std::vector<MSym> syms;
    syms.emplace_back(11, "MID", 200000, true);      // $20.00, cents
    syms.emplace_back(22, "BIG", 5000000, true);     // $500.00: $0.01 stubs fall outside the window
    syms.emplace_back(33, "PNY", 5000, true);        // $0.50: sub-dollar, $0.0001 ticks
    syms.emplace_back(44, "SKIP", 300000, false);    // untracked: must be ignored

    Stream st;
    { itch::SystemEventMsg m{}; m.msg_type = 'S'; m.event_code = 'O'; st.put(m); }
    for (auto& s : syms) put_directory(st, s.locate, s.name);

    OrderId next_ref = 1000;
    auto gen_price = [&](MSym& s, Side side) -> uint32_t {
        const int r = static_cast<int>(U(0, 999));
        const int64_t tick = s.scale;   // raw units per tick
        if (r < 15) return side == Side::Bid ? 100u : s.mid_raw * 4;              // stub (far for BIG)
        if (r < 20) return side == Side::Bid ? s.mid_raw * 3 : 100u;              // way through: crossing, maybe off-book better
        if (r < 30 && s.scale == 100) return s.mid_raw - static_cast<uint32_t>(U(1, 99));   // sub-penny
        if (r < 60) return static_cast<uint32_t>(s.mid_raw + (side == Side::Bid ? 1 : -1) * U(0, 3) * tick); // lock/cross
        return static_cast<uint32_t>(s.mid_raw + (side == Side::Bid ? -1 : 1) * U(1, 60) * tick);
    };

    for (long step = 0; step < steps; ++step) {
        MSym& s = syms[static_cast<std::size_t>(U(0, 3))];
        if (rng() % 500 == 0) s.mid_raw = static_cast<uint32_t>(s.mid_raw + U(-20, 20) * s.scale);  // drift
        const int r = static_cast<int>(U(0, 99));
        const bool drain = (step / 5000) % 2 == 1;

        if (r < (drain ? 20 : 42) || s.orders.empty()) {                       // add
            const Side side = (rng() & 1) ? Side::Bid : Side::Ask;
            const uint32_t raw = gen_price(s, side);
            const uint32_t qty = static_cast<uint32_t>(U(1, 500));
            const OrderId ref = next_ref++;
            put_add(st, s.locate, ref, side, raw, qty, rng() % 10 == 0);
            ++s.exp.adds;
            s.insert(ref, side, raw, qty);
        } else if (r < 60) {                                                   // delete
            const auto ref = s.pick(rng); if (!ref) continue;
            put_delete(st, s.locate, *ref);
            ++s.exp.deletes;
            s.remove(*ref);
        } else if (r < 70) {                                                   // partial cancel
            const auto ref = s.pick(rng); if (!ref) continue;
            const uint32_t q = s.orders[*ref].qty;
            if (q < 2) continue;
            const uint32_t sh = static_cast<uint32_t>(U(1, q - 1));
            put_cancel(st, s.locate, *ref, sh);
            ++s.exp.cancels;
            s.reduce(*ref, sh);
        } else if (r < 85) {                                                   // E execution
            std::optional<OrderId> ref;
            const Side side = (rng() & 1) ? Side::Bid : Side::Ask;
            if (rng() % 5 != 0) {   // realistic: front of the best in-book level
                if (auto b = s.best(side)) ref = s.lv[MSym::si(side)][*b].front();
            }
            if (!ref) ref = s.pick(rng);
            if (!ref) continue;
            const auto o = s.orders[*ref];
            const uint32_t sh = static_cast<uint32_t>(U(1, o.qty));
            put_exec(st, s.locate, *ref, sh);
            ++s.exp.executions;
            if (s.in_window(o.raw)) {
                const auto b = s.best(o.side);
                ++((b && *b == o.raw) ? s.exp.exec_at_best : s.exp.exec_not_at_best);
                ++((s.lv[MSym::si(o.side)][o.raw].front() == *ref) ? s.exp.exec_at_front : s.exp.exec_not_at_front);
            } else {
                ++s.exp.off_book_executions;
            }
            s.reduce(*ref, sh);
        } else if (r < 88) {                                                   // C execution
            const auto ref = s.pick(rng); if (!ref) continue;
            const auto o = s.orders[*ref];
            const uint32_t sh = static_cast<uint32_t>(U(1, o.qty));
            put_exec_px(st, s.locate, *ref, sh, o.raw + 1);
            ++s.exp.executions;
            if (!s.in_window(o.raw)) ++s.exp.off_book_executions;
            s.reduce(*ref, sh);
        } else if (r < 97) {                                                   // replace
            const auto ref = s.pick(rng); if (!ref) continue;
            const Side side = s.orders[*ref].side;
            const uint32_t raw = gen_price(s, side);
            const uint32_t qty = static_cast<uint32_t>(U(1, 500));
            const OrderId nref = next_ref++;
            put_replace(st, s.locate, *ref, nref, raw, qty);
            ++s.exp.replaces;
            s.remove(*ref);
            s.insert(nref, side, raw, qty);
        } else if (r < 99) {
            put_trade(st, s.locate, s.mid_raw);
        } else {
            put_unknown(st);
        }
    }
    { itch::SystemEventMsg m{}; m.msg_type = 'S'; m.event_code = 'C'; st.put(m); }

    if (write_path) {   // dump the stream as an ITCH file, e.g. to run itch_replay on it
        FILE* f = std::fopen(write_path, "wb");
        CHECK(f != nullptr);
        CHECK(std::fwrite(st.buf.data(), 1, st.buf.size(), f) == st.buf.size());
        std::fclose(f);
        std::printf("Wrote %zu messages (%.1f MB) to %s\n", static_cast<std::size_t>(st.messages),
                    static_cast<double>(st.buf.size()) / 1e6, write_path);
        return;
    }

    // ---- Replay ----
    std::vector<replay::SymbolSetup> setups;
    for (auto& s : syms)
        if (s.tracked) setups.push_back({s.locate, s.name, s.anchor, s.scale});
    auto builder = std::make_unique<replay::BookBuilder>(setups, 1u << 16);
    const itch::FrameStats fs = itch::for_each_message(st.buf.data(), st.buf.size(), *builder);
    CHECK(fs.ended_cleanly);
    CHECK(fs.total_messages == st.messages);
    CHECK(fs.total_bytes_consumed == st.buf.size());

    // ---- Compare ----
    for (auto& s : syms) {
        const replay::SymbolBook* sb = builder->find(s.locate);
        if (!s.tracked) { CHECK(sb == nullptr); continue; }
        CHECK(sb != nullptr);
        const auto& g = sb->stats;
        const auto& e = s.exp;
        CHECK(g.adds == e.adds && g.deletes == e.deletes && g.cancels == e.cancels);
        CHECK(g.executions == e.executions && g.replaces == e.replaces);
        CHECK(g.exec_at_best == e.exec_at_best && g.exec_not_at_best == e.exec_not_at_best);
        CHECK(g.exec_at_front == e.exec_at_front && g.exec_not_at_front == e.exec_not_at_front);
        CHECK(g.off_book_far == e.off_book_far && g.off_book_better == e.off_book_better);
        CHECK(g.off_book_subpenny == e.off_book_subpenny);
        CHECK(g.off_book_executions == e.off_book_executions);
        CHECK(g.crossing_events == e.crossing_events);
        CHECK(g.peak_book_orders == e.peak_book_orders);
        CHECK(g.errors() == 0);

        // Every order: in the book with the right side/price/qty, or off-book.
        CHECK(sb->book->order_count() + sb->off_book.size() == s.orders.size());
        for (const auto& [ref, o] : s.orders) {
            if (s.in_window(o.raw)) {
                const OrderNode* n = sb->book->find(ref);
                CHECK(n != nullptr);
                CHECK(n->qty == o.qty && n->side == o.side);
                CHECK(sb->book->price_of(*n) == static_cast<Price>(o.raw / s.scale));
            } else {
                auto it = sb->off_book.find(ref);
                CHECK(it != sb->off_book.end());
                CHECK(it->second.qty == o.qty && it->second.side == o.side && it->second.raw_price == o.raw);
            }
        }
        // Every in-book queue, in time order.
        for (Side side : {Side::Bid, Side::Ask}) {
            for (const auto& [raw, ids] : s.lv[MSym::si(side)]) {
                if (!s.in_window(raw)) continue;
                std::vector<OrderId> got;
                sb->book->for_each_order(side, static_cast<Price>(raw / s.scale),
                                         [&](const OrderNode& n) { got.push_back(n.id); });
                CHECK((got == std::vector<OrderId>(ids.begin(), ids.end())));
            }
        }
        const auto mb = s.best(Side::Bid), ma = s.best(Side::Ask);
        const auto bb = sb->book->best_bid(), ba = sb->book->best_ask();
        CHECK(mb.has_value() == bb.has_value() && (!mb || *bb == static_cast<Price>(*mb / s.scale)));
        CHECK(ma.has_value() == ba.has_value() && (!ma || *ba == static_cast<Price>(*ma / s.scale)));

        std::printf("  seed %llu %-4s adds=%llu del=%llu x=%llu exec=%llu repl=%llu | @best %llu/%llu @front %llu/%llu"
                    " | offbook far/better/subpenny/execs %llu/%llu/%llu/%llu | crossing %llu | live %zu\n",
                    (unsigned long long)seed, s.name.c_str(),
                    (unsigned long long)g.adds, (unsigned long long)g.deletes, (unsigned long long)g.cancels,
                    (unsigned long long)g.executions, (unsigned long long)g.replaces,
                    (unsigned long long)g.exec_at_best, (unsigned long long)(g.exec_at_best + g.exec_not_at_best),
                    (unsigned long long)g.exec_at_front, (unsigned long long)(g.exec_at_front + g.exec_not_at_front),
                    (unsigned long long)g.off_book_far, (unsigned long long)g.off_book_better,
                    (unsigned long long)g.off_book_subpenny, (unsigned long long)g.off_book_executions,
                    (unsigned long long)g.crossing_events, s.orders.size());
    }

    // The std::function wrapper must agree with the generator on per-type counts.
    const itch::ParseStats ps = itch::parse_itch_buffer(st.buf.data(), st.buf.size(), itch::ItchCallbacks{});
    CHECK(ps.ended_cleanly && ps.total_messages == st.messages);
    for (int t = 0; t < 256; ++t) {
        auto it = ps.counts_by_type.find(static_cast<char>(t));
        CHECK((it == ps.counts_by_type.end() ? 0 : it->second) == st.counts[t]);
    }
    // Truncated buffer: must stop at the last whole message and say so.
    const itch::FrameStats tr = itch::for_each_message(st.buf.data(), st.buf.size() - 1, *builder);
    CHECK(!tr.ended_cleanly && tr.total_messages == st.messages - 1);
}

// Usage: itch_replay_test                       run the tests
//        itch_replay_test --write <file> <steps> write a synthetic ITCH file instead
int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--write") {
        run(1, std::atol(argv[3]), argv[2]);
        return 0;
    }
    for (uint64_t seed = 1; seed <= 4; ++seed) run(seed, 150000);
    std::printf("\nAll ITCH replay tests passed (%ld checks)\n", g_checks);
    return 0;
}
