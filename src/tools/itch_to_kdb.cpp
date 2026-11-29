// itch_to_kdb.cpp
//
// ITCH file -> rebuilt order books -> trades + top-of-book quotes -> q.
//
//   itch_to_kdb <file> [--top N | --symbols A,B,...] [--host H] [--port P] [--batch ROWS]
//
// Start q first, with the schema loaded:
//   q q/schema.q -p 5001
//
// Steps:
//   1-3. Same setup passes as itch_replay: symbol directory, median-price
//        anchors, sizing replay (see replay/symbol_setup.hpp).
//   4.   Connect, call reset[] (sync) so reruns don't double-count.
//   5.   Replay through MarketDataTap -> KdbPublisher: rows are batched
//        column-wise and sent async as upd[`trade|`quote; cols]. Timed.
//   6.   finish(): flush + one sync round trip, so q has processed all of it.
//   7.   Ask q for (count trade; count quote) and compare with rows sent.
//        q doesn't report errors from async messages back to the sender,
//        so this is how a rejected batch gets noticed.
//
// Then, in the q session:  \l q/analytics.q

#include "analytics/kdb_publisher.hpp"
#include "protocol/itch_parser.hpp"
#include "replay/market_data_tap.hpp"
#include "replay/symbol_setup.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace hft;

namespace {

double secs_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

[[noreturn]] void usage(const char* argv0) {
    std::fprintf(stderr,
        "Usage: %s <itch-file> [--top N] [--symbols A,B,...] [--host H] [--port P] [--batch ROWS]\n"
        "  --top N         publish the N symbols with the most adds (default 5)\n"
        "  --symbols LIST  publish these symbols instead\n"
        "  --host H        q host (default localhost)\n"
        "  --port P        q port (default 5001)\n"
        "  --batch ROWS    rows per async batch (default 50000)\n"
        "q must be running with q/schema.q loaded:  q q/schema.q -p 5001\n", argv0);
    std::exit(1);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) usage(argv[0]);
    const char* path = argv[1];
    std::size_t top_n = 5;
    std::string host = "localhost";
    int port = 5001;
    std::size_t batch = 50'000;
    std::vector<std::string> wanted;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) usage(argv[0]);
        if (a == "--top") top_n = std::strtoul(argv[++i], nullptr, 10);
        else if (a == "--host") host = argv[++i];
        else if (a == "--port") port = std::atoi(argv[++i]);
        else if (a == "--batch") batch = std::strtoul(argv[++i], nullptr, 10);
        else if (a == "--symbols") {
            const std::string list = argv[++i];
            for (std::size_t p = 0; p <= list.size();) {
                const std::size_t q = std::min(list.find(',', p), list.size());
                if (q > p) wanted.push_back(list.substr(p, q - p));
                p = q + 1;
            }
        } else usage(argv[0]);
    }

    // Connect first: no point scanning 3 GB if q isn't there.
    analytics::KdbPublisher pub(batch);
    if (!pub.connect(host, port)) {
        std::fprintf(stderr, "%s\nStart q first:  q q/schema.q -p %d\n", pub.error().c_str(), port);
        return 1;
    }
    if (!pub.call("reset[]")) {
        std::fprintf(stderr, "%s\nIs q/schema.q loaded in that q process?\n", pub.error().c_str());
        return 1;
    }
    std::printf("Connected to q at %s:%d, tables reset\n", host.c_str(), port);

    const int fd = open(path, O_RDONLY);
    if (fd < 0) { std::fprintf(stderr, "Failed to open %s\n", path); return 1; }
    struct stat st{};
    if (fstat(fd, &st) != 0) { std::fprintf(stderr, "fstat failed\n"); return 1; }
    const auto size = static_cast<std::size_t>(st.st_size);
    void* mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) { std::fprintf(stderr, "mmap failed\n"); return 1; }
    madvise(mapped, size, MADV_SEQUENTIAL);
    const auto* data = static_cast<const uint8_t*>(mapped);

    auto t0 = std::chrono::steady_clock::now();
    replay::Directory dir;
    const itch::FrameStats fs1 = replay::scan_directory(data, size, dir);
    if (!fs1.ended_cleanly) { std::fprintf(stderr, "ITCH framing broken\n"); return 1; }
    std::vector<std::string> missing;
    const auto chosen = replay::choose_symbols(dir, top_n, wanted, missing);
    for (const auto& m : missing) std::fprintf(stderr, "  symbol %s not in this file, skipped\n", m.c_str());
    std::vector<replay::SymbolSetup> setups = replay::anchor_symbols(data, size, dir, chosen);
    if (setups.empty()) { std::fprintf(stderr, "No symbols to publish\n"); return 1; }
    std::string err;
    if (!replay::size_books(data, size, setups, err)) { std::fprintf(stderr, "Sizing failed: %s\n", err.c_str()); return 1; }
    std::printf("Setup passes: %.2f s. Publishing:", secs_since(t0));
    for (const auto& su : setups) {
        std::printf(" %s", su.symbol.c_str());
        pub.set_symbol(su.locate, su.symbol);
    }
    std::printf("\n");

    // ---- Timed: replay -> tap -> publisher -> q ----
    replay::BookBuilder books(setups, 0);
    replay::MarketDataTap<analytics::KdbPublisher> tap(books, pub);
    t0 = std::chrono::steady_clock::now();
    const itch::FrameStats fs = itch::for_each_message(data, size, tap);
    const double replay_s = secs_since(t0);
    const bool finished = pub.finish();
    const double total_s = secs_since(t0);
    munmap(mapped, size);
    close(fd);

    if (!finished || !pub.ok()) {
        std::fprintf(stderr, "Publishing failed: %s\n", pub.error().c_str());
        return 2;
    }

    uint64_t book_errors = 0;
    for (const auto& sb : books.books()) book_errors += sb->stats.errors();

    std::printf("\n========== Published ==========\n");
    std::printf("ITCH messages replayed : %llu\n", (unsigned long long)fs.total_messages);
    std::printf("Trades sent            : %llu\n", (unsigned long long)pub.trades_sent());
    std::printf("Quotes sent            : %llu\n", (unsigned long long)pub.quotes_sent());
    std::printf("Async batches          : %llu (up to %zu rows each)\n",
                (unsigned long long)pub.batches_sent(), batch);
    std::printf("Replay + send          : %.3f s\n", replay_s);
    std::printf("Until q had all of it  : %.3f s  (%.1f M rows/s end to end)\n", total_s,
                static_cast<double>(pub.trades_sent() + pub.quotes_sent()) / total_s / 1e6);
    std::printf("Book sync errors       : %llu (should be 0)\n", (unsigned long long)book_errors);

    int64_t nt = -1, nq = -1;
    if (!pub.table_counts(nt, nq)) {
        std::fprintf(stderr, "Count check failed: %s\n", pub.error().c_str());
        return 2;
    }
    const bool match = nt == static_cast<int64_t>(pub.trades_sent()) &&
                       nq == static_cast<int64_t>(pub.quotes_sent());
    std::printf("Rows in q              : trade %lld, quote %lld -> %s\n", (long long)nt, (long long)nq,
                match ? "MATCH" : "MISMATCH (q rejected some batches: check the q console)");
    std::printf("\nNext, in the q session:  \\l q/analytics.q\n");
    return match ? 0 : 2;
}
