// kdb_publisher.cpp: the only file that sees k.h for the publisher.

#include "analytics/kdb_publisher.hpp"

#include <cstring>

#ifndef KXVER
#define KXVER 3
#endif
extern "C" {
#include "k.h"
}

namespace analytics {

void KdbPublisher::TradeCols::clear() {
    time.clear(); locate.clear(); price.clear(); size.clear();
    side.clear(); kind.clear(); match.clear(); seq.clear();
}
void KdbPublisher::TradeCols::reserve(std::size_t n) {
    time.reserve(n); locate.reserve(n); price.reserve(n); size.reserve(n);
    side.reserve(n); kind.reserve(n); match.reserve(n); seq.reserve(n);
}
void KdbPublisher::QuoteCols::clear() {
    time.clear(); locate.clear(); bid.clear(); bsize.clear(); ask.clear(); asize.clear(); seq.clear();
}
void KdbPublisher::QuoteCols::reserve(std::size_t n) {
    time.reserve(n); locate.reserve(n); bid.reserve(n); bsize.reserve(n);
    ask.reserve(n); asize.reserve(n); seq.reserve(n);
}

KdbPublisher::KdbPublisher(std::size_t batch_rows)
    : batch_rows_(batch_rows ? batch_rows : 1), names_(65536), interned_(65536, nullptr) {
    trades_.reserve(batch_rows_);
    quotes_.reserve(batch_rows_);
}

KdbPublisher::~KdbPublisher() { close(); }

bool KdbPublisher::connect(const std::string& host, int port, const std::string& user_pass) {
    close();
    // k.h predates const-correctness, hence the casts (same as KX's examples).
    handle_ = khpu(const_cast<char*>(host.c_str()), port, const_cast<char*>(user_pass.c_str()));
    if (handle_ > 0) return true;
    // khpu: <0 = couldn't connect, 0 = connected but access denied.
    error_ = handle_ < 0 ? "could not connect to q at " + host + ":" + std::to_string(port)
                         : "q refused the login (access denied)";
    handle_ = -1;
    return false;
}

void KdbPublisher::close() {
    if (handle_ > 0) kclose(handle_);
    handle_ = -1;
}

void KdbPublisher::set_symbol(uint16_t locate, const std::string& name) {
    names_[locate] = name;
    interned_[locate] = nullptr;
}

char* KdbPublisher::symbol(uint16_t locate) {
    char*& s = interned_[locate];
    if (!s) s = ss(const_cast<char*>(names_[locate].c_str()));   // needs memory set up by khpu
    return s;
}

void KdbPublisher::trade(const hft::replay::TradeRow& r) {
    trades_.time.push_back(static_cast<int64_t>(r.time_ns));
    trades_.locate.push_back(r.locate);
    trades_.price.push_back(r.price);
    trades_.size.push_back(r.size);
    trades_.side.push_back(r.side);
    trades_.kind.push_back(r.kind);
    trades_.match.push_back(r.match);
    trades_.seq.push_back(r.seq);
    if (trades_.rows() >= batch_rows_) send_trades();
}

void KdbPublisher::quote(const hft::replay::QuoteRow& r) {
    quotes_.time.push_back(static_cast<int64_t>(r.time_ns));
    quotes_.locate.push_back(r.locate);
    quotes_.bid.push_back(r.bid);
    quotes_.bsize.push_back(r.bsize);
    quotes_.ask.push_back(r.ask);
    quotes_.asize.push_back(r.asize);
    quotes_.seq.push_back(r.seq);
    if (quotes_.rows() >= batch_rows_) send_quotes();
}

namespace {
template <class T>
K vec(int type, const std::vector<T>& v) {
    K x = ktn(type, static_cast<J>(v.size()));
    if (!v.empty()) std::memcpy(kG(x), v.data(), v.size() * sizeof(T));
    return x;
}
} // namespace

// Column order must match the table definitions in q/schema.q.
bool KdbPublisher::send_trades() {
    const std::size_t n = trades_.rows();
    if (n == 0) return true;
    if (handle_ <= 0) { error_ = "not connected"; trades_.clear(); return false; }
    K sym = ktn(KS, static_cast<J>(n));
    for (std::size_t i = 0; i < n; ++i) kS(sym)[i] = symbol(trades_.locate[i]);
    K cols = knk(8,
                 vec(KN, trades_.time),     // time  : timespan (ns since midnight)
                 sym,                       // sym   : symbol
                 vec(KF, trades_.price),    // price : float
                 vec(KJ, trades_.size),     // size  : long
                 vec(KC, trades_.side),     // side  : char
                 vec(KC, trades_.kind),     // kind  : char
                 vec(KJ, trades_.match),    // matchno : long (ITCH match number)
                 vec(KJ, trades_.seq));     // seq   : long
    // Async (negative handle). k() takes ownership of its arguments.
    K r = k(-handle_, const_cast<char*>("upd"), ks(const_cast<char*>("trade")), cols, (K)0);
    trades_.clear();
    if (!r) { error_ = "network error sending trades"; return false; }
    trades_sent_ += n;
    ++batches_sent_;
    return true;
}

bool KdbPublisher::send_quotes() {
    const std::size_t n = quotes_.rows();
    if (n == 0) return true;
    if (handle_ <= 0) { error_ = "not connected"; quotes_.clear(); return false; }
    K sym = ktn(KS, static_cast<J>(n));
    for (std::size_t i = 0; i < n; ++i) kS(sym)[i] = symbol(quotes_.locate[i]);
    K cols = knk(7,
                 vec(KN, quotes_.time),     // time  : timespan
                 sym,                       // sym   : symbol
                 vec(KF, quotes_.bid),      // bid   : float (0n when empty)
                 vec(KJ, quotes_.bsize),    // bsize : long
                 vec(KF, quotes_.ask),      // ask   : float (0n when empty)
                 vec(KJ, quotes_.asize),    // asize : long
                 vec(KJ, quotes_.seq));     // seq   : long
    K r = k(-handle_, const_cast<char*>("upd"), ks(const_cast<char*>("quote")), cols, (K)0);
    quotes_.clear();
    if (!r) { error_ = "network error sending quotes"; return false; }
    quotes_sent_ += n;
    ++batches_sent_;
    return true;
}

bool KdbPublisher::flush() {
    const bool a = send_trades();
    const bool b = send_quotes();
    return a && b;
}

bool KdbPublisher::finish() {
    if (!flush()) return false;
    return call("");   // sync round trip: q has now processed every earlier async message
}

bool KdbPublisher::call(const std::string& expr) {
    if (handle_ <= 0) { error_ = "not connected"; return false; }
    K r = k(handle_, const_cast<char*>(expr.c_str()), (K)0);
    if (!r) { error_ = "network error on: " + expr; return false; }
    if (r->t == -128) {
        error_ = std::string("q error '") + (r->s ? r->s : "?") + "' on: " + expr;
        r0(r);
        return false;
    }
    r0(r);
    return true;
}

bool KdbPublisher::table_counts(int64_t& trades, int64_t& quotes) {
    if (handle_ <= 0) { error_ = "not connected"; return false; }
    K r = k(handle_, const_cast<char*>("(count trade;count quote)"), (K)0);
    if (!r) { error_ = "network error on count query"; return false; }
    bool good = false;
    if (r->t == -128) {
        error_ = std::string("q error '") + (r->s ? r->s : "?") + "' (is q/schema.q loaded?)";
    } else if (r->t == KJ && r->n == 2) {
        trades = kJ(r)[0];
        quotes = kJ(r)[1];
        good = true;
    } else {
        error_ = "unexpected reply to count query";
    }
    r0(r);
    return good;
}

} // namespace analytics
