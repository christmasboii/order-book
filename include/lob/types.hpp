#pragma once
#include <cstdint>

namespace lob {

using OrderId = std::uint64_t;
using Price = std::int64_t;  // price in ticks (e.g. paise / cents), never floating point
using Qty = std::uint32_t;

enum class Side : std::uint8_t { Buy, Sell };

// Time in force:
//  GTC - rests on the book until filled or cancelled
//  IOC - immediate-or-cancel: fill what you can now, drop the rest
//  FOK - fill-or-kill: fill the whole quantity now, or do nothing
enum class Tif : std::uint8_t { GTC, IOC, FOK };

struct Trade {
    OrderId maker_id;  // the resting order
    OrderId taker_id;  // the incoming (aggressive) order
    Side taker_side;
    Price price;       // always the maker's price
    Qty qty;
    Qty maker_remaining;  // 0 means the resting order is now fully filled
};

enum class RejectReason : std::uint8_t { None, DuplicateId, ZeroQty, UnknownId, FokUnfillable, BadPrice };

inline const char* to_string(RejectReason r) {
    switch (r) {
        case RejectReason::None: return "none";
        case RejectReason::DuplicateId: return "duplicate_id";
        case RejectReason::ZeroQty: return "zero_qty";
        case RejectReason::UnknownId: return "unknown_id";
        case RejectReason::FokUnfillable: return "fok_unfillable";
        case RejectReason::BadPrice: return "bad_price";
    }
    return "?";
}

}  // namespace lob
