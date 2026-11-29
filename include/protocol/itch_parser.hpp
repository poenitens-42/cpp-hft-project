#pragma once

#include "protocol/itch_messages.hpp"
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <functional>

// Streaming reader for NASDAQ ITCH 5.0 files as distributed by NASDAQ's
// free historical samples (emi.nasdaq.com) — 2-byte big-endian length
// prefix, then the message body (no other framing).
//
// Verified against real production bytes (S030220-v50-bx.txt, BX
// exchange, 2020-03-02): first message decodes as length=12, type='S',
// event_code='O' (Start of Messages); second decodes as length=39,
// type='R' (Stock Directory) with a valid space-padded symbol. See
// project notes for the full byte-level walkthrough.
//
// Design: mmap the whole file (zero-copy read), walk it once using the
// self-describing length prefix to skip message types we don't have
// structs for — no per-type length table needed. Each recognized
// message is memcpy'd into a stack-local struct (not reinterpret_cast
// over the mmap'd bytes) to stay unconditionally well-defined and
// bounds-safe; see itch_messages.hpp for why memcpy over cast here.

namespace hft::itch {

// One callback per message type this parser knows how to decode.
// All default to no-ops — set only the ones you need.
struct ItchCallbacks {
    std::function<void(const SystemEventMsg&)> on_system_event;
    std::function<void(const StockDirectoryMsg&)> on_stock_directory;
    std::function<void(const AddOrderMsg&)> on_add_order;
    std::function<void(const AddOrderMPIDMsg&)> on_add_order_mpid;
    std::function<void(const OrderExecutedMsg&)> on_order_executed;
    std::function<void(const OrderExecutedWithPriceMsg&)> on_order_executed_with_price;
    std::function<void(const OrderCancelMsg&)> on_order_cancel;
    std::function<void(const OrderDeleteMsg&)> on_order_delete;
    std::function<void(const OrderReplaceMsg&)> on_order_replace;
    std::function<void(const TradeMsg&)> on_trade;
};

// Summary stats gathered during a parse pass — useful for validating
// framing integrity across an entire file before trusting it for replay.
struct ParseStats {
    uint64_t total_messages = 0;
    uint64_t total_bytes_consumed = 0;
    std::unordered_map<char, uint64_t> counts_by_type;
    uint64_t truncated_at_offset = 0;   // 0 if the file ended cleanly
    bool ended_cleanly = false;
};

// ------------------------------------------------------------
// for_each_message: the zero-overhead path.
//
// Walks the length-prefixed stream and calls h.on(const XxxMsg&) for
// each recognized type that Handler has an overload for. Dispatch is
// resolved at compile time (if constexpr + requires), so handler calls
// can inline, unlike the std::function callbacks below. Types the
// handler doesn't handle are skipped via the length prefix. Messages
// whose length doesn't match the struct size are skipped too.
// ------------------------------------------------------------
struct FrameStats {
    uint64_t total_messages = 0;
    uint64_t total_bytes_consumed = 0;
    uint64_t truncated_at_offset = 0;   // 0 if the buffer ended cleanly
    bool ended_cleanly = false;
};

namespace detail {
template <class Msg, class Handler>
inline void dispatch_if_handled(Handler& h, const uint8_t* body, uint16_t len) {
    if constexpr (requires(Handler& x, const Msg& m) { x.on(m); }) {
        if (len == Msg::SIZE) [[likely]] {
            Msg m;
            std::memcpy(&m, body, sizeof(m));
            h.on(m);
        }
    }
}
} // namespace detail

template <class Handler>
inline FrameStats for_each_message(const uint8_t* data, size_t size, Handler& h) {
    FrameStats st;
    size_t pos = 0;
    while (pos + 2 <= size) {
        const uint16_t len = be16(data + pos);
        const size_t start = pos + 2;
        if (len == 0 || start + len > size) [[unlikely]] {
            st.truncated_at_offset = pos;
            st.total_bytes_consumed = pos;
            return st;
        }
        const uint8_t* body = data + start;
        if constexpr (requires(Handler& x, uint8_t t) { x.on_any(t); }) h.on_any(body[0]);
        switch (body[0]) {
            case 'S': detail::dispatch_if_handled<SystemEventMsg>(h, body, len); break;
            case 'R': detail::dispatch_if_handled<StockDirectoryMsg>(h, body, len); break;
            case 'A': detail::dispatch_if_handled<AddOrderMsg>(h, body, len); break;
            case 'F': detail::dispatch_if_handled<AddOrderMPIDMsg>(h, body, len); break;
            case 'E': detail::dispatch_if_handled<OrderExecutedMsg>(h, body, len); break;
            case 'C': detail::dispatch_if_handled<OrderExecutedWithPriceMsg>(h, body, len); break;
            case 'X': detail::dispatch_if_handled<OrderCancelMsg>(h, body, len); break;
            case 'D': detail::dispatch_if_handled<OrderDeleteMsg>(h, body, len); break;
            case 'U': detail::dispatch_if_handled<OrderReplaceMsg>(h, body, len); break;
            case 'P': detail::dispatch_if_handled<TradeMsg>(h, body, len); break;
            default: break;   // other ITCH 5.0 types: skipped via the length prefix
        }
        ++st.total_messages;
        pos = start + len;
    }
    st.total_bytes_consumed = pos;
    st.ended_cleanly = (pos == size);
    if (!st.ended_cleanly) st.truncated_at_offset = pos;
    return st;
}

// ------------------------------------------------------------
// parse_itch_buffer: the original std::function API, kept for
// itch_stats and other tools where convenience beats speed.
// Implemented on top of for_each_message.
//
// Parses `data` (length `size`) as a stream of length-prefixed ITCH
// messages, invoking `cb` for every recognized type and tallying
// per-type counts for every type (recognized or not). Returns stats so
// the caller can verify the whole buffer was consumed without truncation.
// ------------------------------------------------------------
namespace detail {
struct CallbackAdapter {
    const ItchCallbacks& cb;
    uint64_t counts[256] = {};
    void on_any(uint8_t t) { ++counts[t]; }
    void on(const SystemEventMsg& m)            { if (cb.on_system_event) cb.on_system_event(m); }
    void on(const StockDirectoryMsg& m)         { if (cb.on_stock_directory) cb.on_stock_directory(m); }
    void on(const AddOrderMsg& m)               { if (cb.on_add_order) cb.on_add_order(m); }
    void on(const AddOrderMPIDMsg& m)           { if (cb.on_add_order_mpid) cb.on_add_order_mpid(m); }
    void on(const OrderExecutedMsg& m)          { if (cb.on_order_executed) cb.on_order_executed(m); }
    void on(const OrderExecutedWithPriceMsg& m) { if (cb.on_order_executed_with_price) cb.on_order_executed_with_price(m); }
    void on(const OrderCancelMsg& m)            { if (cb.on_order_cancel) cb.on_order_cancel(m); }
    void on(const OrderDeleteMsg& m)            { if (cb.on_order_delete) cb.on_order_delete(m); }
    void on(const OrderReplaceMsg& m)           { if (cb.on_order_replace) cb.on_order_replace(m); }
    void on(const TradeMsg& m)                  { if (cb.on_trade) cb.on_trade(m); }
};
} // namespace detail

inline ParseStats parse_itch_buffer(const uint8_t* data, size_t size, const ItchCallbacks& cb) {
    detail::CallbackAdapter ad{cb};
    const FrameStats fs = for_each_message(data, size, ad);
    ParseStats stats;
    stats.total_messages = fs.total_messages;
    stats.total_bytes_consumed = fs.total_bytes_consumed;
    stats.truncated_at_offset = fs.truncated_at_offset;
    stats.ended_cleanly = fs.ended_cleanly;
    for (int t = 0; t < 256; ++t)
        if (ad.counts[t]) stats.counts_by_type[static_cast<char>(t)] = ad.counts[t];
    return stats;
}

} // namespace hft::itch
