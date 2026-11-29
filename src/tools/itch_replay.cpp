// itch_replay.cpp
//
// Rebuilds limit order books from a NASDAQ ITCH 5.0 file and reports
// throughput plus validation counters per symbol.
//
//   itch_replay <file> [--top N] [--symbols AAPL,MSFT,...] [--max-orders M]
//
// Passes over the mmap'd file:
//   1. Symbol directory + add counts per stock_locate (picks --top N most
//      active symbols if --symbols isn't given). Also faults the file in.
//   2. Collect add/replace prices for the chosen symbols. Each book's
//      price window is centred on the symbol's MEDIAN order price, not on
//      its first order (which could be a $0.01 stub quote), and the tick
//      scale is cents for stocks >= $1, $0.0001 below that.
//   3. Sizing replay (untimed, unless --max-orders is given): rebuild once
//      to measure each symbol's peak resting orders. Starts small (64K
//      orders per book) and retries 4x larger only if a book fills up:
//      allocating huge sizing books up front can push the mmap'd file out
//      of the page cache, which then makes the timed passes read from disk.
//      The order pool and id hash map are then sized to that peak + 25%,
//      rounded up to a power of two. This matters: an oversized hash map
//      spreads lookups over more cache lines than needed, and was ~1.7x
//      slower on a synthetic file (262,144 vs 4,096 capacity for ~800
//      live orders).
//   4. Residency check: mincore() reports how much of the file is in RAM.
//      If it isn't all resident, the file is read through once more.
//   5. Timed, 3 rounds of three passes:
//        framing : walk the length prefixes, no handlers
//        routing : full decode + stock_locate routing, but no books are
//                  tracked, so every message is dropped after routing
//        replay  : the real thing, into freshly built, right-sized books
//      Reports the min and median of each. From the minimums:
//        routing - framing = decode/dispatch cost, spread over ALL messages
//        replay - routing  = book work, spread over the book messages
//      Only reported if the residency check passed.
//
// See replay/book_builder.hpp for what each validation counter means.

#include "protocol/itch_parser.hpp"
#include "replay/book_builder.hpp"
#include "replay/symbol_setup.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace hft;

namespace {

struct FramingOnly {};   // no handlers: for_each_message just walks the length prefixes

// Fraction of the mapping's pages currently in RAM.
double resident_fraction(void* addr, std::size_t size) {
    const long page = sysconf(_SC_PAGESIZE);
    const std::size_t pages = (size + static_cast<std::size_t>(page) - 1) / static_cast<std::size_t>(page);
    std::vector<unsigned char> vec(pages);
    if (mincore(addr, size, vec.data()) != 0) return -1.0;
    std::size_t in = 0;
    for (unsigned char v : vec) in += (v & 1);
    return static_cast<double>(in) / static_cast<double>(pages);
}

// Read one byte per page so the kernel brings the whole file in.
uint64_t touch_pages(const uint8_t* data, std::size_t size) {
    uint64_t sum = 0;
    for (std::size_t i = 0; i < size; i += 4096) sum += data[i];
    return sum;
}

double secs_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

double dollars(Price ticks, uint32_t scale) {
    return static_cast<double>(ticks) * scale / 10000.0;
}

double pct(uint64_t a, uint64_t b) { return (a + b) ? 100.0 * static_cast<double>(a) / static_cast<double>(a + b) : 0.0; }

[[noreturn]] void usage(const char* argv0) {
    std::fprintf(stderr,
        "Usage: %s <itch-file> [--top N] [--symbols A,B,...] [--max-orders M]\n"
        "  --top N         rebuild the N symbols with the most adds (default 10)\n"
        "  --symbols LIST  rebuild these symbols instead\n"
        "  --max-orders M  fixed order pool size per book (default: measured per symbol)\n", argv0);
    std::exit(1);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) usage(argv[0]);
    const char* path = argv[1];
    std::size_t top_n = 10;
    uint32_t max_orders = 0;   // 0 = size each book from a measured peak
    std::vector<std::string> wanted;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) usage(argv[0]);
        if (a == "--top") top_n = std::strtoul(argv[++i], nullptr, 10);
        else if (a == "--max-orders") max_orders = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--symbols") {
            std::string list = argv[++i];
            for (std::size_t p = 0; p <= list.size();) {
                const std::size_t q = std::min(list.find(',', p), list.size());
                if (q > p) wanted.push_back(list.substr(p, q - p));
                p = q + 1;
            }
        } else usage(argv[0]);
    }

    const int fd = open(path, O_RDONLY);
    if (fd < 0) { std::fprintf(stderr, "Failed to open %s\n", path); return 1; }
    struct stat st{};
    if (fstat(fd, &st) != 0) { std::fprintf(stderr, "fstat failed\n"); return 1; }
    const auto size = static_cast<std::size_t>(st.st_size);
    void* mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) { std::fprintf(stderr, "mmap failed\n"); return 1; }
    madvise(mapped, size, MADV_SEQUENTIAL);
    const auto* data = static_cast<const uint8_t*>(mapped);
    std::printf("Mapped %s: %.2f GB\n", path, static_cast<double>(size) / 1e9);

    // ---- Pass 1: directory + activity ----
    auto t0 = std::chrono::steady_clock::now();
    replay::Directory dir;
    const itch::FrameStats fs1 = replay::scan_directory(data, size, dir);
    std::printf("Pass 1 (directory, also faults the file in): %.2f s, %llu messages, %s\n",
                secs_since(t0), static_cast<unsigned long long>(fs1.total_messages),
                fs1.ended_cleanly ? "framing clean" : "FRAMING BROKEN");
    if (!fs1.ended_cleanly) return 1;

    std::vector<std::string> missing;
    const std::vector<uint16_t> chosen = replay::choose_symbols(dir, top_n, wanted, missing);
    for (const auto& m : missing) std::fprintf(stderr, "  symbol %s not in this file, skipped\n", m.c_str());
    if (chosen.empty()) { std::fprintf(stderr, "No symbols to rebuild\n"); return 1; }

    // ---- Pass 2: median price per chosen symbol -> anchor + scale ----
    t0 = std::chrono::steady_clock::now();
    std::vector<replay::SymbolSetup> setups = replay::anchor_symbols(data, size, dir, chosen);
    std::printf("Pass 2 (median prices for %zu symbols): %.2f s\n", setups.size(), secs_since(t0));

    // ---- Pass 3: sizing replay ----
    if (max_orders == 0) {
        t0 = std::chrono::steady_clock::now();
        std::string err;
        uint32_t cap = 0;
        if (!replay::size_books(data, size, setups, err, &cap)) {
            std::fprintf(stderr, "Sizing failed: %s; rerun with --max-orders\n", err.c_str());
            return 1;
        }
        std::printf("Pass 3 (sizing replay, untimed, %u orders per sizing book): %.2f s\n",
                    cap, secs_since(t0));
    }

    // ---- Pass 4: make sure the file is in RAM ----
    double res = resident_fraction(mapped, size);
    std::printf("Pass 4 (residency): %.1f%% of file in page cache", res * 100.0);
    if (res >= 0 && res < 0.999) {
        t0 = std::chrono::steady_clock::now();
        volatile uint64_t sink = touch_pages(data, size);
        (void)sink;
        res = resident_fraction(mapped, size);
        std::printf(", re-read in %.2f s -> %.1f%%", secs_since(t0), res * 100.0);
    }
    std::printf("\n");
    const bool resident = res >= 0.999;
    if (!resident)
        std::printf("  WARNING: file not fully in RAM (not enough free memory?). Timings below include disk reads.\n");

    std::size_t total_mb = 0;
    for (const auto& su : setups) {
        const std::size_t cap = su.max_orders ? su.max_orders : max_orders;
        total_mb += (2 * OrderBook::kLevels * 24 + cap * (32 + 32)) >> 20;
    }
    std::printf("Books: %zu (~%zu MB total)\n", setups.size(), total_mb);

    // ---- Pass 5: timed rounds ----
    constexpr int kRounds = 3;
    std::vector<double> framing_t, routing_t, replay_t;
    itch::FrameStats fs3{}, fs4{};
    std::unique_ptr<replay::BookBuilder> builder;
    for (int r = 0; r < kRounds; ++r) {
        FramingOnly fo;
        t0 = std::chrono::steady_clock::now();
        fs3 = itch::for_each_message(data, size, fo);
        framing_t.push_back(secs_since(t0));

        auto router = std::make_unique<replay::BookBuilder>(std::vector<replay::SymbolSetup>{}, 1024);
        t0 = std::chrono::steady_clock::now();
        itch::for_each_message(data, size, *router);
        routing_t.push_back(secs_since(t0));

        builder = std::make_unique<replay::BookBuilder>(setups, max_orders);
        t0 = std::chrono::steady_clock::now();
        fs4 = itch::for_each_message(data, size, *builder);
        replay_t.push_back(secs_since(t0));
        std::printf("  round %d: framing %.3f s, routing %.3f s, replay %.3f s\n",
                    r + 1, framing_t.back(), routing_t.back(), replay_t.back());
    }
    std::vector<double> fsorted = framing_t, osorted = routing_t, rsorted = replay_t;
    std::sort(fsorted.begin(), fsorted.end());
    std::sort(osorted.begin(), osorted.end());
    std::sort(rsorted.begin(), rsorted.end());
    const double framing_s = fsorted.front();
    const double routing_s = osorted.front();
    const double replay_s = rsorted.front();

    munmap(mapped, size);
    close(fd);

    // ---- Report ----
    replay::SymbolStats tot;
    uint64_t book_msgs = 0;
    for (const auto& sb : builder->books()) {
        const auto& s = sb->stats;
        book_msgs += s.adds + s.deletes + s.cancels + s.executions + s.replaces;
        tot.exec_at_best += s.exec_at_best;         tot.exec_not_at_best += s.exec_not_at_best;
        tot.exec_at_front += s.exec_at_front;       tot.exec_not_at_front += s.exec_not_at_front;
        tot.off_book_far += s.off_book_far;         tot.off_book_better += s.off_book_better;
        tot.off_book_subpenny += s.off_book_subpenny; tot.off_book_executions += s.off_book_executions;
        tot.unknown_ref += s.unknown_ref;           tot.overfill += s.overfill;
        tot.duplicate_id += s.duplicate_id;         tot.pool_full += s.pool_full;
        tot.other_error += s.other_error;           tot.crossing_events += s.crossing_events;
    }

    std::printf("\n========== Throughput ==========\n");
    std::printf("Messages in file        : %llu\n", static_cast<unsigned long long>(fs4.total_messages));
    std::printf("Framing-only, min of %d  : %.3f s  (median %.3f s, %.1f M msg/s)\n", kRounds,
                framing_s, fsorted[kRounds / 2], static_cast<double>(fs3.total_messages) / framing_s / 1e6);
    std::printf("Routing-only, min of %d  : %.3f s  (median %.3f s, %.1f M msg/s)\n", kRounds,
                routing_s, osorted[kRounds / 2], static_cast<double>(fs3.total_messages) / routing_s / 1e6);
    std::printf("Full replay, min of %d   : %.3f s  (median %.3f s, %.1f M msg/s, %.1f ns/msg over the whole file)\n",
                kRounds, replay_s, rsorted[kRounds / 2],
                static_cast<double>(fs4.total_messages) / replay_s / 1e6,
                replay_s * 1e9 / static_cast<double>(fs4.total_messages));
    std::printf("Book messages applied   : %llu (%.1f%% of file) to %zu books\n",
                static_cast<unsigned long long>(book_msgs),
                100.0 * static_cast<double>(book_msgs) / static_cast<double>(fs4.total_messages),
                builder->books().size());
    const double total = static_cast<double>(fs4.total_messages);
    if (!resident) {
        std::printf("Cost breakdown          : not reported (file wasn't fully in RAM)\n");
    } else {
        std::printf("Decode + dispatch       : %.1f ns per message, all messages (routing - framing)\n",
                    (routing_s - framing_s) * 1e9 / total);
        if (replay_s > routing_s)
            std::printf("Book work               : %.1f ns per book message (replay - routing)\n",
                        (replay_s - routing_s) * 1e9 / static_cast<double>(std::max<uint64_t>(book_msgs, 1)));
        else
            std::printf("Book work               : not reported (replay <= routing: within noise)\n");
    }

    std::printf("\n========== Per symbol ==========\n");
    std::printf("%-6s %9s %9s %9s %8s %8s %8s %7s %7s %8s %7s %8s %8s %8s %13s\n",
                "symbol", "median$", "adds", "deletes", "cancels", "execs", "replaces",
                "@best%", "@front%", "offbook", "errors", "crossing", "peak", "capacity", "end orders");
    for (const auto& sb : builder->books()) {
        const auto& s = sb->stats;
        const auto& su = sb->setup;
        std::printf("%-6s %9.2f %9llu %9llu %8llu %8llu %8llu %7.2f %7.2f %8llu %7llu %8llu %8u %8u %6u+%-6zu\n",
                    su.symbol.c_str(), dollars(su.anchor_ticks, su.scale),
                    (unsigned long long)s.adds, (unsigned long long)s.deletes,
                    (unsigned long long)s.cancels, (unsigned long long)s.executions,
                    (unsigned long long)s.replaces,
                    pct(s.exec_at_best, s.exec_not_at_best), pct(s.exec_at_front, s.exec_not_at_front),
                    (unsigned long long)(s.off_book_far + s.off_book_better + s.off_book_subpenny),
                    (unsigned long long)s.errors(), (unsigned long long)s.crossing_events,
                    s.peak_book_orders, sb->book->capacity(), sb->book->order_count(), sb->off_book.size());
    }
    std::printf("(end orders = still in book + still off-book after the last message)\n");

    std::printf("\n========== Validation (all rebuilt symbols) ==========\n");
    std::printf("Executions at best price       : %.3f%%  (%llu not at best)\n",
                pct(tot.exec_at_best, tot.exec_not_at_best), (unsigned long long)tot.exec_not_at_best);
    std::printf("Executions at front of queue   : %.3f%%  (%llu not at front)\n",
                pct(tot.exec_at_front, tot.exec_not_at_front), (unsigned long long)tot.exec_not_at_front);
    std::printf("Unknown order refs             : %llu\n", (unsigned long long)tot.unknown_ref);
    std::printf("Overfills (exec/cancel > qty)  : %llu\n", (unsigned long long)tot.overfill);
    std::printf("Duplicate refs / pool full     : %llu / %llu\n",
                (unsigned long long)tot.duplicate_id, (unsigned long long)tot.pool_full);
    std::printf("Off-book: far / better / sub-penny : %llu / %llu / %llu\n",
                (unsigned long long)tot.off_book_far, (unsigned long long)tot.off_book_better,
                (unsigned long long)tot.off_book_subpenny);
    std::printf("Executions of off-book orders  : %llu  (should be 0: window missed live prices if not)\n",
                (unsigned long long)tot.off_book_executions);
    std::printf("Adds/replaces leaving book locked or crossed : %llu\n",
                (unsigned long long)tot.crossing_events);
    return 0;
}
