// kdb_publisher_test.cpp
//
// Tests KdbPublisher without a real q process. A forked child process plays
// q: it speaks the kdb+ IPC handshake, decodes every message with the
// official C API's d9(), checks the call shape (upd[`trade|`quote; cols]),
// every column's q type and length, answers sync calls ("", reset[] and the
// count query), and finally reports checksums of everything it received.
// The parent publishes deterministic rows over several batches and compares
// the child's checksums with its own.
//
// What this does NOT test: that q/schema.q accepts these columns. That
// needs real q; the column types here are the ones schema.q declares.

#include "analytics/kdb_publisher.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef KXVER
#define KXVER 3
#endif
extern "C" {
#include "k.h"
}

static long g_checks = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        ++g_checks;                                                                       \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s\n  at %s:%d\n", #cond, __FILE__, __LINE__); \
            std::exit(1);                                                                 \
        }                                                                                 \
    } while (0)

using hft::replay::QuoteRow;
using hft::replay::TradeRow;

// Order-sensitive checksum over everything that went into one table.
struct Summary {
    int64_t rows = 0, batches = 0;
    uint64_t h = 1469598103934665603ull;   // FNV-1a over all column bytes, row by row
    void mix(const void* p, std::size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        for (std::size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    }
    void mix_str(const char* s) { mix(s, std::strlen(s) + 1); }
    bool operator==(const Summary& o) const { return rows == o.rows && batches == o.batches && h == o.h; }
};

static const char* kSyms[] = {"SPY", "QQQ", "AAPL"};

// ------------------------------------------------------------
// Fake q (child process)
// ------------------------------------------------------------
static bool read_full(int fd, void* buf, std::size_t n) {
    auto* p = static_cast<uint8_t*>(buf);
    while (n) {
        const ssize_t r = read(fd, p, n);
        if (r <= 0) return false;
        p += r;
        n -= static_cast<std::size_t>(r);
    }
    return true;
}

static void reply(int fd, K x) {
    K s = b9(3, x);
    kG(s)[1] = 2;   // message type: response
    CHECK(write(fd, kG(s), static_cast<std::size_t>(s->n)) == s->n);
    r0(s);
    r0(x);
}

static int fake_q(int listen_fd, int report_fd) {
    khp(const_cast<char*>(""), -1);   // initialise the C API's memory without a connection
    const int c = accept(listen_fd, nullptr, nullptr);
    CHECK(c >= 0);
    char ch;
    do { CHECK(read_full(c, &ch, 1)); } while (ch != 0);   // "user:pass" + capability byte + NUL
    const uint8_t capability = 3;
    CHECK(write(c, &capability, 1) == 1);

    Summary tr, qt;
    for (;;) {
        uint8_t hdr[8];
        if (!read_full(c, hdr, 8)) break;   // client closed: done
        CHECK(hdr[0] == 1);                 // little endian
        uint32_t len;
        std::memcpy(&len, hdr + 4, 4);
        K bytes = ktn(KG, len);
        std::memcpy(kG(bytes), hdr, 8);
        CHECK(read_full(c, kG(bytes) + 8, len - 8));
        K msg = d9(bytes);
        r0(bytes);
        CHECK(msg && msg->t != -128);

        if (hdr[1] == 0) {   // async: ("upd"; `trade|`quote; columns)
            CHECK(msg->t == 0 && msg->n == 3);
            K fn = kK(msg)[0], tbl = kK(msg)[1], cols = kK(msg)[2];
            CHECK(fn->t == KC && fn->n == 3 && std::memcmp(kC(fn), "upd", 3) == 0);
            CHECK(tbl->t == -KS);
            const bool is_trade = std::strcmp(tbl->s, "trade") == 0;
            CHECK(is_trade || std::strcmp(tbl->s, "quote") == 0);
            static const int trade_types[] = {KN, KS, KF, KJ, KC, KC, KJ, KJ};
            static const int quote_types[] = {KN, KS, KF, KJ, KF, KJ, KJ};
            const int ncols = is_trade ? 8 : 7;
            const int* types = is_trade ? trade_types : quote_types;
            CHECK(cols->t == 0 && cols->n == ncols);
            const J n = kK(cols)[0]->n;
            CHECK(n > 0);
            for (int j = 0; j < ncols; ++j) {
                CHECK(kK(cols)[j]->t == types[j]);
                CHECK(kK(cols)[j]->n == n);
            }
            Summary& s = is_trade ? tr : qt;
            for (J i = 0; i < n; ++i)
                for (int j = 0; j < ncols; ++j) {
                    K col = kK(cols)[j];
                    switch (col->t) {
                        case KS: s.mix_str(kS(col)[i]); break;
                        case KC: s.mix(&kC(col)[i], 1); break;
                        default: s.mix(&kJ(col)[i], 8); break;   // KN, KF, KJ: all 8 bytes
                    }
                }
            s.rows += n;
            ++s.batches;
        } else {             // sync: a string to evaluate
            CHECK(hdr[1] == 1 && msg->t == KC);
            const std::string q(reinterpret_cast<char*>(kC(msg)), static_cast<std::size_t>(msg->n));
            if (q.empty() || q == "reset[]") {
                if (!q.empty()) tr = Summary{}, qt = Summary{};
                K null = ka(101);    // generic null (::); ka() leaves the value byte unset,
                null->g = 0;         // and b9() reads it, so set it explicitly
                reply(c, null);
            } else if (q == "(count trade;count quote)") {
                K r = ktn(KJ, 2);
                kJ(r)[0] = tr.rows;
                kJ(r)[1] = qt.rows;
                reply(c, r);
            } else {
                std::fprintf(stderr, "fake q: unexpected sync query: %s\n", q.c_str());
                return 1;
            }
        }
        r0(msg);
    }
    CHECK(write(report_fd, &tr, sizeof tr) == sizeof tr);
    CHECK(write(report_fd, &qt, sizeof qt) == sizeof qt);
    return 0;
}

// ------------------------------------------------------------
// Parent: the same checksums over the rows it publishes
// ------------------------------------------------------------
static void mix_trade(Summary& s, const TradeRow& r) {
    const int64_t t = static_cast<int64_t>(r.time_ns);
    s.mix(&t, 8); s.mix_str(kSyms[r.locate]); s.mix(&r.price, 8); s.mix(&r.size, 8);
    s.mix(&r.side, 1); s.mix(&r.kind, 1); s.mix(&r.match, 8); s.mix(&r.seq, 8);
}
static void mix_quote(Summary& s, const QuoteRow& r) {
    const int64_t t = static_cast<int64_t>(r.time_ns);
    s.mix(&t, 8); s.mix_str(kSyms[r.locate]); s.mix(&r.bid, 8); s.mix(&r.bsize, 8);
    s.mix(&r.ask, 8); s.mix(&r.asize, 8); s.mix(&r.seq, 8);
}

int main() {
    // Nothing listening on this port: connect must fail cleanly.
    {
        analytics::KdbPublisher p;
        CHECK(!p.connect("127.0.0.1", 1));
        CHECK(!p.ok());
        std::printf("  connect to a dead port: \"%s\"\n", p.error().c_str());
    }

    const int lfd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;   // any free port
    CHECK(bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    CHECK(listen(lfd, 1) == 0);
    socklen_t alen = sizeof addr;
    CHECK(getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
    const int port = ntohs(addr.sin_port);

    int pipefd[2];
    CHECK(pipe(pipefd) == 0);
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(pipefd[0]);
        _exit(fake_q(lfd, pipefd[1]));
    }
    close(pipefd[1]);
    close(lfd);

    constexpr std::size_t kBatch = 1000;
    analytics::KdbPublisher pub(kBatch);
    CHECK(pub.connect("127.0.0.1", port));
    for (uint16_t l = 0; l < 3; ++l) pub.set_symbol(l, kSyms[l]);
    CHECK(pub.call("reset[]"));

    std::mt19937_64 rng(42);
    Summary want_tr, want_qt;
    const double nan = std::nan("");
    constexpr int kTrades = 12'345, kQuotes = 23'456;
    int ti = 0, qi = 0;
    while (ti < kTrades || qi < kQuotes) {   // interleaved, like the real tap
        if (ti < kTrades && (qi >= kQuotes || rng() % 3 == 0)) {
            TradeRow r{34'200'000'000'000ull + static_cast<uint64_t>(ti) * 1000,
                       static_cast<uint16_t>(rng() % 3), 100.0 + static_cast<double>(rng() % 10000) / 100.0,
                       static_cast<int64_t>(rng() % 1000 + 1), "BS "[rng() % 3], "ECP"[rng() % 3],
                       static_cast<int64_t>(rng()), static_cast<int64_t>(ti) * 2};
            pub.trade(r);
            mix_trade(want_tr, r);
            ++ti;
        } else {
            QuoteRow r{34'200'000'000'000ull + static_cast<uint64_t>(qi) * 700,
                       static_cast<uint16_t>(rng() % 3),
                       rng() % 20 == 0 ? nan : 99.0 + static_cast<double>(rng() % 100) / 100.0,
                       static_cast<int64_t>(rng() % 5000),
                       rng() % 20 == 0 ? nan : 100.0 + static_cast<double>(rng() % 100) / 100.0,
                       static_cast<int64_t>(rng() % 5000), static_cast<int64_t>(qi) * 2 + 1};
            pub.quote(r);
            mix_quote(want_qt, r);
            ++qi;
        }
    }
    CHECK(pub.finish());
    CHECK(pub.ok());
    want_tr.rows = kTrades; want_tr.batches = (kTrades + kBatch - 1) / kBatch;
    want_qt.rows = kQuotes; want_qt.batches = (kQuotes + kBatch - 1) / kBatch;
    CHECK(pub.trades_sent() == static_cast<uint64_t>(kTrades));
    CHECK(pub.quotes_sent() == static_cast<uint64_t>(kQuotes));

    int64_t nt = -1, nq = -1;
    CHECK(pub.table_counts(nt, nq));
    CHECK(nt == kTrades && nq == kQuotes);
    pub.close();

    Summary got_tr, got_qt;
    CHECK(read_full(pipefd[0], &got_tr, sizeof got_tr));
    CHECK(read_full(pipefd[0], &got_qt, sizeof got_qt));
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    CHECK(got_tr == want_tr);
    CHECK(got_qt == want_qt);
    std::printf("  trades: %lld rows in %lld batches, quotes: %lld rows in %lld batches, checksums match\n",
                (long long)got_tr.rows, (long long)got_tr.batches, (long long)got_qt.rows, (long long)got_qt.batches);
    std::printf("All kdb publisher tests passed (%ld checks)\n", g_checks);
    return 0;
}
