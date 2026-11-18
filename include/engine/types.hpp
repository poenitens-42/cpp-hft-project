#pragma once

#include <cmath>
#include <cstdint>
#include <limits>

namespace hft {

// Prices are integer ticks everywhere inside the engine. Conversion from
// a decimal price happens once at the boundary (wire decode, config).
using Price   = int64_t;
using Qty     = uint32_t;   // ITCH share counts are uint32
using OrderId = uint64_t;   // ITCH order reference numbers are uint64

enum class Side : uint8_t { Bid = 0, Ask = 1 };

// What the book does with an order that would lock or cross it.
//   Reject: return Result::WouldCross (order entry; this book doesn't match)
//   Allow:  accept it. For market-data replay, where the exchange has
//           already done the matching and a feed can legitimately show
//           a locked/crossed book (e.g. during a halt before a re-open
//           cross). Each side's best is still tracked independently.
enum class CrossPolicy : uint8_t { Reject, Allow };

enum class Result : uint8_t {
    Ok = 0,
    InvalidQty,   // zero qty, or reduce by more than the resting qty
    OutOfRange,   // price outside the book's tick window
    WouldCross,   // bid >= best ask, or ask <= best bid (this book does not match)
    PoolFull,     // no free order nodes
    DuplicateId,  // order id is already live
    UnknownId,    // order id is not live
};

constexpr const char* to_string(Result r) {
    switch (r) {
        case Result::Ok:          return "Ok";
        case Result::InvalidQty:  return "InvalidQty";
        case Result::OutOfRange:  return "OutOfRange";
        case Result::WouldCross:  return "WouldCross";
        case Result::PoolFull:    return "PoolFull";
        case Result::DuplicateId: return "DuplicateId";
        case Result::UnknownId:   return "UnknownId";
    }
    return "?";
}

// Null index for pool links and map lookups.
inline constexpr uint32_t kNil = std::numeric_limits<uint32_t>::max();

// Boundary-only conversions. llround rounds to nearest and handles
// negative prices correctly, unlike "+0.5 then truncate".
inline Price to_ticks(double price, double tick_size) {
    return static_cast<Price>(std::llround(price / tick_size));
}
inline double to_price(Price ticks, double tick_size) {
    return static_cast<double>(ticks) * tick_size;
}

inline constexpr double kEsTickSize = 0.25;

} // namespace hft
