// book_bench.cpp
//
// In-process order book benchmark. No sockets, no kernel: replays a
// pre-generated add/cancel workload straight into the book, so the
// numbers are the book alone (bench_client measures the full TCP path).
//
// Workload: same policy as bench_client. Bids 1..80 ticks below 18000,
// asks 1..80 above, qty 1..10, depth held in a band around 300 orders
// per side by force-add below half target / force-cancel at target.
// Cancels pick a uniformly random resting order (so they hit the middle
// of queues, not just the front).
//
// Two measurements:
//   1. Throughput: the whole replay timed once with steady_clock.
//      ns/op = total / ops. No per-op timer overhead.
//   2. Batched latency: blocks of 64 ops bracketed with lfence;rdtsc ...
//      rdtscp, bracket cost subtracted, divided by 64. Distribution of
//      per-block averages. Works even when the TSC is coarse.
//   3. Single-op latency: each op bracketed on its own. Only meaningful
//      if the TSC ticks finely. Some CPUs (e.g. the Ryzen 7 7730U this
//      was developed on) advance the TSC in ~20-cycle (10 ns) jumps and
//      bump by +1 on repeated reads within a jump, so a single op can't
//      be resolved below ~10 ns. The program detects that and says so.
//
// Usage: book_bench [measured_ops] [max_orders]
//        defaults: 2,000,000 ops, 65,536 max orders
//
// max_orders sizes the pool and the id map (map = 2x, 16 B/slot). It
// matters a lot: the hash spreads ids across the whole map, so once the
// map outgrows L2 nearly every lookup is a cache miss. See README.

#include "engine/order_book.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>
#include <vector>

#include <x86intrin.h>

namespace {

inline uint64_t tsc_start() {
    uint32_t lo, hi;
    __asm__ volatile("lfence\n\trdtsc\n\t" : "=a"(lo), "=d"(hi)::"memory");
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

inline uint64_t tsc_end() {
    uint32_t lo, hi, aux;
    __asm__ volatile("rdtscp\n\t" : "=a"(lo), "=d"(hi), "=c"(aux)::"memory");
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

double calibrate_tsc_ghz() {
    using namespace std::chrono;
    const auto w0 = steady_clock::now();
    const uint64_t t0 = tsc_start();
    std::this_thread::sleep_for(milliseconds(200));
    const uint64_t t1 = tsc_end();
    const auto w1 = steady_clock::now();
    return static_cast<double>(t1 - t0) /
           static_cast<double>(duration_cast<nanoseconds>(w1 - w0).count());
}

struct Op {
    uint64_t id;
    int64_t  ticks;
    uint32_t qty;
    uint8_t  is_cancel;
    uint8_t  is_bid;
};

std::vector<Op> make_workload(std::size_t n, uint64_t seed) {
    constexpr std::size_t kTarget = 300;
    constexpr int64_t kBase = 18000;
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> tick(1, 80), qty(1, 10), side(0, 1);
    std::uniform_real_distribution<double> coin(0.0, 1.0);
    std::vector<uint64_t> resting[2];
    std::vector<Op> ops;
    ops.reserve(n);
    uint64_t next_id = 1;
    for (std::size_t i = 0; i < n; ++i) {
        const int s = side(rng);
        auto& r = resting[s];
        const bool cancel = r.size() >= kTarget ? true
                          : r.size() < kTarget / 2 ? false
                          : coin(rng) < 0.5;
        if (cancel) {
            const std::size_t k = std::uniform_int_distribution<std::size_t>(0, r.size() - 1)(rng);
            ops.push_back({r[k], 0, 0, 1, static_cast<uint8_t>(s == 0)});
            r[k] = r.back();
            r.pop_back();
        } else {
            const bool bid = s == 0;
            const int64_t px = bid ? kBase - tick(rng) : kBase + tick(rng);
            ops.push_back({next_id, px, static_cast<uint32_t>(qty(rng)), 0, static_cast<uint8_t>(bid)});
            r.push_back(next_id++);
        }
    }
    return ops;
}

// ---- Book adapter (the only part that knows the book's API) ----
struct Book {
    explicit Book(uint32_t max_orders) : b(max_orders) {}
    hft::OrderBook b;
    bool apply(const Op& op) {
        return (op.is_cancel ? b.cancel(op.id)
                             : b.add(op.id, op.is_bid ? hft::Side::Bid : hft::Side::Ask,
                                     op.ticks, op.qty)) == hft::Result::Ok;
    }
};
// ----------------------------------------------------------------

// Detects a coarse TSC. Reads it back to back with plain rdtsc (no
// lfence: a fenced read is slow enough that two reads never share one
// jump, which hides the effect) and records each change. A fine-grained
// TSC can't step by 1 between reads, since rdtsc itself takes ~20+
// cycles. A coarse TSC that bumps by +1 on repeated reads within one
// jump steps by 1 often (~16% of changes on a Ryzen 7 7730U).
// Returns the most common step > 2 cycles if coarse, 0 if fine.
uint64_t coarse_tsc_quantum() {
    std::vector<uint64_t> steps;
    steps.reserve(500'000);
    uint64_t prev = __rdtsc();
    for (int i = 0; i < 500'000; ++i) {
        const uint64_t t = __rdtsc();
        if (t != prev) { steps.push_back(t - prev); prev = t; }
    }
    if (steps.empty()) return 0;
    std::sort(steps.begin(), steps.end());
    std::size_t ones = 0;
    std::vector<std::pair<uint64_t, std::size_t>> counts;
    for (std::size_t i = 0; i < steps.size();) {
        std::size_t j = i;
        while (j < steps.size() && steps[j] == steps[i]) ++j;
        if (steps[i] == 1) ones = j - i;
        else if (steps[i] > 2) counts.push_back({steps[i], j - i});
        i = j;
    }
    if (ones * 100 < steps.size() || counts.empty()) return 0;   // < 1% bumps: fine-grained
    return std::max_element(counts.begin(), counts.end(),
                            [](auto& x, auto& y) { return x.second < y.second; })->first;
}

double pct(const std::vector<double>& v, double p) {
    const double idx = p / 100.0 * static_cast<double>(v.size() - 1);
    const auto lo = static_cast<std::size_t>(idx);
    const std::size_t hi = std::min(lo + 1, v.size() - 1);
    return v[lo] + (idx - static_cast<double>(lo)) * (v[hi] - v[lo]);
}

} // namespace

int main(int argc, char** argv) {
    const std::size_t measured = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 2'000'000;
    const auto max_orders = static_cast<uint32_t>(
        argc > 2 ? std::strtoul(argv[2], nullptr, 10) : 65'536);
    const std::size_t warmup = 100'000;
    const std::vector<Op> ops = make_workload(warmup + measured, 42);

    const double ghz = calibrate_tsc_ghz();
    std::printf("TSC %.3f GHz | %zu warmup + %zu measured ops | max_orders %u\n",
                ghz, warmup, measured, max_orders);

    // ---- 1. Throughput: 5 runs, fresh book each ----
    std::vector<double> runs;
    std::size_t rejects = 0;
    for (int run = 0; run < 5; ++run) {
        auto book = std::make_unique<Book>(max_orders);
        for (std::size_t i = 0; i < warmup; ++i) book->apply(ops[i]);
        std::size_t ok = 0;
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t i = warmup; i < ops.size(); ++i) ok += book->apply(ops[i]);
        const auto t1 = std::chrono::steady_clock::now();
        rejects = measured - ok;
        runs.push_back(static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) /
            static_cast<double>(measured));
    }
    std::sort(runs.begin(), runs.end());
    std::printf("\nThroughput (whole replay timed once, 5 runs)\n");
    std::printf("  ns/op   best %.2f  median %.2f  worst %.2f\n", runs.front(), runs[2], runs.back());
    std::printf("  Mops/s  %.1f (median)\n", 1e3 / runs[2]);
    std::printf("  rejected ops: %zu (expected 0)\n", rejects);

    // Bracket cost, measured with nothing inside.
    std::vector<uint64_t> empty(200'000);
    for (auto& e : empty) { const uint64_t a = tsc_start(); const uint64_t b = tsc_end(); e = b - a; }
    std::sort(empty.begin(), empty.end());
    const uint64_t overhead = empty[empty.size() / 2];
    const uint64_t quantum = coarse_tsc_quantum();
    std::printf("\nTimer: bracket overhead %.1f ns, ", static_cast<double>(overhead) / ghz);
    if (quantum) std::printf("TSC is COARSE: ticks in ~%llu-cycle (~%.1f ns) jumps\n",
                             static_cast<unsigned long long>(quantum),
                             static_cast<double>(quantum) / ghz);
    else         std::printf("TSC ticks finely\n");

    volatile std::size_t sink = 0;

    // ---- 2. Batched latency ----
    {
        constexpr std::size_t kBatch = 64;
        auto book = std::make_unique<Book>(max_orders);
        for (std::size_t i = 0; i < warmup; ++i) book->apply(ops[i]);
        std::vector<double> ns;
        ns.reserve(measured / kBatch);
        for (std::size_t i = warmup; i + kBatch <= ops.size(); i += kBatch) {
            const uint64_t a = tsc_start();
            std::size_t ok = 0;
            for (std::size_t k = 0; k < kBatch; ++k) ok += book->apply(ops[i + k]);
            const uint64_t b = tsc_end();
            sink = sink + ok;
            const uint64_t c = b - a > overhead ? b - a - overhead : 0;
            ns.push_back(static_cast<double>(c) / ghz / kBatch);
        }
        std::sort(ns.begin(), ns.end());
        std::printf("\nBatched latency (avg per op within each block of %zu ops, %zu blocks)\n",
                    kBatch, ns.size());
        std::printf("  p50 %.1f  p90 %.1f  p99 %.1f  p99.9 %.1f  max %.1f  (ns/op)\n",
                    pct(ns, 50), pct(ns, 90), pct(ns, 99), pct(ns, 99.9), ns.back());
    }

    // ---- 3. Single-op latency ----
    {
        auto book = std::make_unique<Book>(max_orders);
        for (std::size_t i = 0; i < warmup; ++i) book->apply(ops[i]);
        std::vector<uint64_t> cyc(measured);
        for (std::size_t i = 0; i < measured; ++i) {
            const uint64_t a = tsc_start();
            const bool r = book->apply(ops[warmup + i]);
            const uint64_t b = tsc_end();
            sink = sink + r;
            cyc[i] = b - a;
        }
        std::vector<double> ns(measured);
        for (std::size_t i = 0; i < measured; ++i)
            ns[i] = static_cast<double>(cyc[i] > overhead ? cyc[i] - overhead : 0) / ghz;
        std::sort(ns.begin(), ns.end());
        std::printf("\nSingle-op latency (each op bracketed, overhead subtracted)%s\n",
                    quantum ? "  [UNRELIABLE below ~1 TSC jump: values snap to multiples of it]" : "");
        std::printf("  p50 %.1f  p90 %.1f  p99 %.1f  p99.9 %.1f  max %.1f  (ns)\n",
                    pct(ns, 50), pct(ns, 90), pct(ns, 99), pct(ns, 99.9), ns.back());
    }
    return 0;
}
