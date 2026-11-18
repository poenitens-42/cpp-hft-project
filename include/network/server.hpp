#pragma once

#include <asio.hpp>
#include <asio/experimental/awaitable_operators.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string_view>

#include "engine/order_book.hpp"
#include "protocol/messages.hpp"
using asio::awaitable;
using asio::co_spawn;
using asio::detached;
using asio::use_awaitable;
using asio::ip::tcp;
namespace this_coro = asio::this_coro;
using namespace asio::experimental::awaitable_operators;

// ------------------------------------------------------------
// RDTSC helpers — server side
//
// Same serialisation discipline as bench_client:
//   lfence + rdtsc  for START (prevents speculative reads before)
//   rdtscp          for END   (implicitly serialises after store)
// ------------------------------------------------------------
inline uint64_t tsc_start() {
    uint32_t lo, hi;
    __asm__ volatile (
        "lfence\n\t"
        "rdtsc\n\t"
        : "=a"(lo), "=d"(hi) :: "memory"
    );
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

inline uint64_t tsc_end() {
    uint32_t lo, hi, aux;
    __asm__ volatile (
        "rdtscp\n\t"
        : "=a"(lo), "=d"(hi), "=c"(aux) :: "memory"
    );
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

class HFTServer {
public:
    HFTServer(asio::io_context& ctx, uint16_t port)
        : ctx_(ctx),
          acceptor_(ctx, tcp::endpoint(tcp::v4(), port))
    {}

    awaitable<void> start() {
        try {
            for (;;) {
                tcp::socket client = co_await acceptor_.async_accept(use_awaitable);
                client.set_option(tcp::no_delay(true));
                co_spawn(ctx_, handle_client(std::move(client)), detached);
            }
        } catch (const std::exception& e) {
            std::cerr << "[Server] Accept error: " << e.what() << "\n";
        }
    }

private:
    // ----------------------------------------------------------
    // handle_client
    //
    // Each connection gets its own OrderBook, so a book is only ever
    // touched by one coroutine and needs no locking. Gives clean,
    // isolated measurements for the benchmark.
    // ----------------------------------------------------------
    awaitable<void> handle_client(tcp::socket client) {
        // ~3.3 MB (two 65536-level arrays, pool, map), so it lives on
        // the heap, allocated once per connection, never on the hot path.
        auto book = std::make_unique<hft::OrderBook>(kMaxOrders);

        // No welcome message: removes one extra read_some() on the client
        // side and a spurious RTT from the first measurement.

        std::array<char, hft::wire::OrderMsg::SIZE> recv_buf{};
        hft::wire::AckMsg ack{};

        try {
            for (;;) {
                // --- Receive exactly one OrderMsg ---
                std::size_t received = 0;
                while (received < hft::wire::OrderMsg::SIZE) {
                    std::size_t n = co_await client.async_read_some(
                        asio::buffer(recv_buf.data() + received,
                                     hft::wire::OrderMsg::SIZE - received),
                        use_awaitable);
                    received += n;
                }

                hft::wire::OrderMsg msg{};
                std::memcpy(&msg, recv_buf.data(), sizeof(msg));

                // Decode outside the timed region. Prices arrive as ticks.
                const auto type = static_cast<hft::wire::MsgType>(msg.type);
                const hft::OrderId id = msg.order_id;
                const hft::Side side = msg.is_bid ? hft::Side::Bid : hft::Side::Ask;
                const hft::Qty qty = msg.quantity > 0 ? static_cast<hft::Qty>(msg.quantity) : 0;

                // --- RDTSC t1: just before LOB call ---
                uint64_t t1 = tsc_start();

                hft::Result res = (type == hft::wire::MsgType::CANCEL)
                    ? book->cancel(id)
                    : book->add(id, side, msg.price_ticks, qty);

                // --- RDTSC t2: just after LOB call ---
                uint64_t t2 = tsc_end();

                if (msg.order_id % 10000 == 0) {
                    std::cerr << "[LOB] order=" << msg.order_id
                              << " resting=" << book->order_count()
                              << " best_rescans=" << book->stats().best_rescans << "\n";
                }

                ack.order_id = msg.order_id;
                ack.t1       = t1;
                ack.t2       = t2;
                ack.accepted = res == hft::Result::Ok ? 1 : 0;
                ack.result   = static_cast<uint8_t>(res);

                co_await asio::async_write(
                    client,
                    asio::buffer(&ack, hft::wire::AckMsg::SIZE),
                    use_awaitable);
            }
        } catch (const std::exception& e) {
            // EOF on disconnect is normal; only log unexpected errors.
            std::string_view what = e.what();
            if (what.find("End of file") == std::string_view::npos &&
                what.find("connection reset") == std::string_view::npos) {
                std::cerr << "[Client] Disconnected: " << e.what() << "\n";
            }
        }
    }

    // Live orders per connection. Deliberately not "as big as possible":
    // the id map is 2x this at 16 B/slot, and once it outgrows L2 every
    // lookup misses cache (1M was ~2x slower per op than 64K in-process,
    // and 4096 vs 1024 still differs by ~40% when the cache is cold).
    // The benchmark peaks around 600 live orders; 4096 leaves ~7x headroom
    // while keeping pool + map at 128 KB each.
    static constexpr uint32_t kMaxOrders = 4096;

    asio::io_context& ctx_;
    tcp::acceptor     acceptor_;
};
