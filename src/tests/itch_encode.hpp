#pragma once

// Test helper: encode ITCH 5.0 messages as wire bytes (2-byte big-endian
// length prefix + message), for building synthetic streams in tests.

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "protocol/itch_messages.hpp"
#include "engine/types.hpp"

namespace itch_test {

using namespace hft;

template <class T>
inline void wbe(uint8_t* dst, T v, int n) {
    for (int i = 0; i < n; ++i) dst[n - 1 - i] = static_cast<uint8_t>((static_cast<uint64_t>(v) >> (8 * i)) & 0xFF);
}

struct Stream {
    std::vector<uint8_t> buf;
    uint64_t counts[256] = {};
    uint64_t messages = 0;

    void raw(const uint8_t* p, uint16_t len) {
        buf.push_back(static_cast<uint8_t>(len >> 8));
        buf.push_back(static_cast<uint8_t>(len & 0xFF));
        buf.insert(buf.end(), p, p + len);
        ++counts[p[0]];
        ++messages;
    }
    template <class M> void put(const M& m) {
        raw(reinterpret_cast<const uint8_t*>(&m), static_cast<uint16_t>(M::SIZE));
    }
};

inline void put_directory(Stream& s, uint16_t locate, const std::string& sym) {
    itch::StockDirectoryMsg m{};
    m.msg_type = 'R';
    wbe(m.stock_locate, locate, 2);
    std::memset(m.stock, ' ', 8);
    std::memcpy(m.stock, sym.data(), sym.size());
    s.put(m);
}

inline void put_add(Stream& s, uint16_t loc, OrderId ref, Side side, uint32_t raw, uint32_t qty, bool mpid) {
    if (mpid) {
        itch::AddOrderMPIDMsg m{};
        m.msg_type = 'F';
        wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8);
        m.buy_sell_indicator = side == Side::Bid ? 'B' : 'S';
        wbe(m.shares, qty, 4); wbe(m.price, raw, 4);
        std::memcpy(m.attribution, "ABCD", 4);
        s.put(m);
    } else {
        itch::AddOrderMsg m{};
        m.msg_type = 'A';
        wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8);
        m.buy_sell_indicator = side == Side::Bid ? 'B' : 'S';
        wbe(m.shares, qty, 4); wbe(m.price, raw, 4);
        s.put(m);
    }
}
inline void put_delete(Stream& s, uint16_t loc, OrderId ref) {
    itch::OrderDeleteMsg m{}; m.msg_type = 'D';
    wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8); s.put(m);
}
inline void put_cancel(Stream& s, uint16_t loc, OrderId ref, uint32_t sh) {
    itch::OrderCancelMsg m{}; m.msg_type = 'X';
    wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8); wbe(m.cancelled_shares, sh, 4); s.put(m);
}
inline void put_exec(Stream& s, uint16_t loc, OrderId ref, uint32_t sh) {
    itch::OrderExecutedMsg m{}; m.msg_type = 'E';
    wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8); wbe(m.executed_shares, sh, 4); s.put(m);
}
inline void put_exec_px(Stream& s, uint16_t loc, OrderId ref, uint32_t sh, uint32_t raw) {
    itch::OrderExecutedWithPriceMsg m{}; m.msg_type = 'C';
    wbe(m.stock_locate, loc, 2); wbe(m.order_ref_number, ref, 8); wbe(m.executed_shares, sh, 4);
    m.printable = 'Y'; wbe(m.execution_price, raw, 4); s.put(m);
}
inline void put_replace(Stream& s, uint16_t loc, OrderId old_ref, OrderId new_ref, uint32_t raw, uint32_t qty) {
    itch::OrderReplaceMsg m{}; m.msg_type = 'U';
    wbe(m.stock_locate, loc, 2); wbe(m.original_order_ref_number, old_ref, 8);
    wbe(m.new_order_ref_number, new_ref, 8); wbe(m.shares, qty, 4); wbe(m.price, raw, 4); s.put(m);
}
inline void put_trade(Stream& s, uint16_t loc, uint32_t raw) {
    itch::TradeMsg m{}; m.msg_type = 'P';
    wbe(m.stock_locate, loc, 2); m.buy_sell_indicator = 'B'; wbe(m.shares, 100u, 4); wbe(m.price, raw, 4); s.put(m);
}
inline void put_unknown(Stream& s) {   // 'H' Stock Trading Action, 25 bytes: no struct, must be skipped
    uint8_t m[25] = {}; m[0] = 'H'; s.raw(m, 25);
}


inline void put_timestamp(uint8_t (&ts)[6], uint64_t ns) { wbe(ts, ns, 6); }

} // namespace itch_test
