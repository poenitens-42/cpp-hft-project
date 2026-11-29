#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "replay/market_data_tap.hpp"

// analytics::KdbPublisher
//
// Streams trade and quote rows to a q process in columnar batches.
// Doubles as the Sink for replay::MarketDataTap.
//
// Wire pattern (the standard kdb+ feedhandler pattern):
//   - rows are buffered column by column (one std::vector per column)
//   - every `batch_rows` rows, the columns become q vectors and are sent
//     ASYNC as  upd[`trade; (col1; col2; ...)]   (no round trip)
//   - finish() sends what's left, then one SYNC call, which returns only
//     after q has processed every async message before it
//
// q never reports errors from async messages back to the sender (they
// only appear on the q console). So callers should verify afterwards with
// table_counts(): if q's row counts don't match rows_sent(), something
// was rejected on the q side.
//
// k.h is only included in kdb_publisher.cpp, so nothing else depends on it.
//
// q side: load q/schema.q, which defines the trade/quote tables, upd and reset.

namespace analytics {

class KdbPublisher {
public:
    explicit KdbPublisher(std::size_t batch_rows = 50'000);
    ~KdbPublisher();

    KdbPublisher(const KdbPublisher&) = delete;
    KdbPublisher& operator=(const KdbPublisher&) = delete;

    // "user:password" may be empty. Returns false and sets error() on failure.
    bool connect(const std::string& host, int port, const std::string& user_pass = "");
    void close();
    bool connected() const { return handle_ > 0; }

    // Symbol name for a stock_locate; must be set before rows for it are sent.
    void set_symbol(uint16_t locate, const std::string& name);

    // MarketDataTap sink interface. Buffers; sends a batch when full.
    void trade(const hft::replay::TradeRow& r);
    void quote(const hft::replay::QuoteRow& r);

    // Send buffered rows (async).
    bool flush();
    // flush() + a sync round trip: returns once q has processed everything.
    bool finish();

    // Synchronous q call; false (with error()) on network or q error.
    bool call(const std::string& expr);
    // Synchronous (count trade; count quote).
    bool table_counts(int64_t& trades, int64_t& quotes);

    bool ok() const { return error_.empty(); }
    const std::string& error() const { return error_; }

    uint64_t trades_sent() const  { return trades_sent_; }
    uint64_t quotes_sent() const  { return quotes_sent_; }
    uint64_t batches_sent() const { return batches_sent_; }

private:
    struct TradeCols {
        std::vector<int64_t>  time;
        std::vector<uint16_t> locate;
        std::vector<double>   price;
        std::vector<int64_t>  size;
        std::vector<char>     side, kind;
        std::vector<int64_t>  match, seq;
        std::size_t rows() const { return time.size(); }
        void clear();
        void reserve(std::size_t n);
    };
    struct QuoteCols {
        std::vector<int64_t>  time;
        std::vector<uint16_t> locate;
        std::vector<double>   bid;
        std::vector<int64_t>  bsize;
        std::vector<double>   ask;
        std::vector<int64_t>  asize;
        std::vector<int64_t>  seq;
        std::size_t rows() const { return time.size(); }
        void clear();
        void reserve(std::size_t n);
    };

    bool send_trades();
    bool send_quotes();
    char* symbol(uint16_t locate);   // interned q symbol

    int handle_ = -1;
    std::size_t batch_rows_;
    TradeCols trades_;
    QuoteCols quotes_;
    std::vector<std::string> names_;
    std::vector<char*> interned_;
    std::string error_;
    uint64_t trades_sent_ = 0, quotes_sent_ = 0, batches_sent_ = 0;
};

} // namespace analytics
