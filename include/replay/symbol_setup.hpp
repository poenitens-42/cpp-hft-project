#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "protocol/itch_parser.hpp"
#include "replay/book_builder.hpp"

// Setup passes shared by the ITCH tools (itch_replay, itch_to_kdb):
//
//   scan_directory  : symbol names (Stock Directory 'R') and add counts per
//                     stock_locate. Also faults the mmap'd file in.
//   choose_symbols  : the --symbols list, or the top N by adds.
//   anchor_symbols  : centre each book's price window on the symbol's
//                     MEDIAN add/replace price (not its first order, which
//                     could be a $0.01 stub quote). Tick scale is cents for
//                     stocks >= $1 and $0.0001 below.
//   size_books      : replay once to measure each book's peak resting
//                     orders, then size each book to peak + 25%, rounded up
//                     to a power of two (min 1024). Starts at 64K orders per
//                     book and retries 4x larger only if a book fills up:
//                     allocating huge sizing books up front can push the
//                     file out of the page cache.

namespace hft::replay {

struct Directory {
    std::vector<std::string> symbol = std::vector<std::string>(65536);
    std::vector<uint64_t> adds = std::vector<uint64_t>(65536, 0);

    void on(const itch::StockDirectoryMsg& m) {
        std::string sym(reinterpret_cast<const char*>(m.stock), 8);
        while (!sym.empty() && sym.back() == ' ') sym.pop_back();
        symbol[m.locate()] = std::move(sym);
    }
    void on(const itch::AddOrderMsg& m)     { ++adds[itch::be16(m.stock_locate)]; }
    void on(const itch::AddOrderMPIDMsg& m) { ++adds[itch::be16(m.stock_locate)]; }
};

inline itch::FrameStats scan_directory(const uint8_t* data, std::size_t size, Directory& dir) {
    return itch::for_each_message(data, size, dir);
}

// Returns chosen locates. Names in `wanted` that aren't in the file go to `missing`.
inline std::vector<uint16_t> choose_symbols(const Directory& dir, std::size_t top_n,
                                            const std::vector<std::string>& wanted,
                                            std::vector<std::string>& missing) {
    std::vector<uint16_t> chosen;
    if (!wanted.empty()) {
        for (const auto& w : wanted) {
            bool found = false;
            for (uint32_t l = 0; l < 65536; ++l)
                if (dir.symbol[l] == w) { chosen.push_back(static_cast<uint16_t>(l)); found = true; break; }
            if (!found) missing.push_back(w);
        }
        return chosen;
    }
    for (uint32_t l = 0; l < 65536; ++l)
        if (dir.adds[l]) chosen.push_back(static_cast<uint16_t>(l));
    std::sort(chosen.begin(), chosen.end(),
              [&](uint16_t a, uint16_t b) { return dir.adds[a] > dir.adds[b]; });
    chosen.resize(std::min(top_n, chosen.size()));
    return chosen;
}

namespace detail {
struct PricePass {
    std::vector<int> slot = std::vector<int>(65536, -1);
    std::vector<std::vector<uint32_t>> prices;
    void take(const uint8_t (&loc)[2], uint32_t raw) {
        const int s = slot[itch::be16(loc)];
        if (s >= 0) prices[static_cast<std::size_t>(s)].push_back(raw);
    }
    void on(const itch::AddOrderMsg& m)     { take(m.stock_locate, m.raw_price()); }
    void on(const itch::AddOrderMPIDMsg& m) { take(m.stock_locate, m.raw_price()); }
    void on(const itch::OrderReplaceMsg& m) { take(m.stock_locate, m.raw_price()); }
};
} // namespace detail

// Symbols with no adds/replaces at all are dropped.
inline std::vector<SymbolSetup> anchor_symbols(const uint8_t* data, std::size_t size,
                                               const Directory& dir,
                                               const std::vector<uint16_t>& chosen) {
    detail::PricePass pp;
    pp.prices.resize(chosen.size());
    for (std::size_t i = 0; i < chosen.size(); ++i) pp.slot[chosen[i]] = static_cast<int>(i);
    itch::for_each_message(data, size, pp);

    std::vector<SymbolSetup> setups;
    for (std::size_t i = 0; i < chosen.size(); ++i) {
        auto& v = pp.prices[i];
        if (v.empty()) continue;
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
        const uint32_t median = v[v.size() / 2];
        SymbolSetup su;
        su.locate = chosen[i];
        su.symbol = dir.symbol[chosen[i]].empty() ? ("#" + std::to_string(chosen[i]))
                                                  : dir.symbol[chosen[i]];
        su.scale = median >= 10000 ? 100 : 1;
        su.anchor_ticks = static_cast<Price>(median / su.scale);
        setups.push_back(su);
        std::vector<uint32_t>().swap(v);
    }
    return setups;
}

// Sets max_orders on every setup. Returns false (with a message) if a book
// still overflows at the largest size tried.
inline bool size_books(const uint8_t* data, std::size_t size, std::vector<SymbolSetup>& setups,
                       std::string& error, uint32_t* final_sizing_cap = nullptr) {
    uint32_t cap = 1u << 16;
    for (;;) {
        auto sizing = std::make_unique<BookBuilder>(setups, cap);
        itch::for_each_message(data, size, *sizing);
        bool full = false;
        for (const auto& sb : sizing->books()) full |= sb->stats.pool_full != 0;
        if (full) {
            if (cap >= (1u << 26)) {
                error = "a book exceeded " + std::to_string(cap) + " resting orders";
                return false;
            }
            cap <<= 2;
            continue;
        }
        for (auto& su : setups) {
            const uint32_t peak = sizing->find(su.locate)->stats.peak_book_orders;
            su.max_orders = std::bit_ceil(std::max<uint32_t>(1024, peak + peak / 4));
        }
        if (final_sizing_cap) *final_sizing_cap = cap;
        return true;
    }
}

} // namespace hft::replay
