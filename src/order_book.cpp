#include "lob/order_book.hpp"

#include <algorithm>

namespace lob {

void Level::push_back(Order* o) noexcept {
    o->level = this;
    o->prev = tail;
    o->next = nullptr;
    if (tail) tail->next = o; else head = o;
    tail = o;
    total_qty += o->qty;
    ++count;
}

void Level::erase(Order* o) noexcept {
    if (o->prev) o->prev->next = o->next; else head = o->next;
    if (o->next) o->next->prev = o->prev; else tail = o->prev;
    total_qty -= o->qty;
    --count;
    o->prev = o->next = nullptr;
    o->level = nullptr;
}

OrderBook::OrderBook(TradeSink sink) : sink_(std::move(sink)) {}

void OrderBook::reserve(std::size_t orders) {
    pool_.reserve(orders);
    index_.reserve(orders);
}

namespace {
// Does an incoming order at `limit` cross a resting level at `level_price`?
inline bool crosses(Side taker, Price limit, Price level_price) {
    return taker == Side::Buy ? level_price <= limit : level_price >= limit;
}
}  // namespace

template <typename Book>
Qty OrderBook::available(const Book& book, Side taker_side, Price limit, Qty want) const {
    // Used by fill-or-kill: is there enough opposite liquidity at acceptable
    // prices? Stops as soon as the answer is known.
    Qty sum = 0;
    for (const auto& [price, level] : book) {
        if (!crosses(taker_side, limit, price)) break;
        sum += level.total_qty;
        if (sum >= want) break;
    }
    return sum;
}

template <typename Book>
Qty OrderBook::match_against(Book& book, OrderId taker, Side taker_side, Price limit, Qty qty, bool has_limit) {
    Qty remaining = qty;
    while (remaining > 0 && !book.empty()) {
        auto it = book.begin();  // best opposite price
        Level& level = it->second;
        if (has_limit && !crosses(taker_side, limit, level.price)) break;

        // Walk the level oldest-first (time priority).
        while (remaining > 0 && level.head) {
            Order* maker = level.head;
            const Qty fill = std::min(remaining, maker->qty);
            remaining -= fill;
            maker->qty -= fill;
            level.total_qty -= fill;
            if (sink_) sink_(Trade{maker->id, taker, taker_side, level.price, fill, maker->qty});
            if (maker->qty == 0) {
                level.erase(maker);
                index_.erase(maker->id);
                pool_.destroy(maker);
            }
        }
        if (!level.head) book.erase(it);
    }
    return qty - remaining;
}

Qty OrderBook::match(OrderId id, Side side, Price limit, Qty qty, bool has_limit) {
    return side == Side::Buy ? match_against(asks_, id, side, limit, qty, has_limit)
                             : match_against(bids_, id, side, limit, qty, has_limit);
}

void OrderBook::rest(OrderId id, Side side, Price price, Qty qty) {
    Order* o = pool_.create(Order{id, side, price, qty});
    // try_emplace: one lookup that either finds or creates the level.
    Level& level = side == Side::Buy ? bids_.try_emplace(price).first->second
                                     : asks_.try_emplace(price).first->second;
    level.price = price;
    level.push_back(o);
    index_.emplace(id, o);
}

Result OrderBook::add_limit(OrderId id, Side side, Price price, Qty qty, Tif tif) {
    Result r;
    if (qty == 0) { r.reject = RejectReason::ZeroQty; return r; }
    if (price <= 0) { r.reject = RejectReason::BadPrice; return r; }
    if (index_.count(id)) { r.reject = RejectReason::DuplicateId; return r; }

    if (tif == Tif::FOK) {
        const Qty avail = side == Side::Buy ? available(asks_, side, price, qty)
                                            : available(bids_, side, price, qty);
        if (avail < qty) { r.reject = RejectReason::FokUnfillable; return r; }
    }

    r.filled = match(id, side, price, qty, /*has_limit=*/true);
    const Qty left = qty - r.filled;
    if (left > 0 && tif == Tif::GTC) {
        rest(id, side, price, left);
        r.resting = left;
    }
    return r;
}

Result OrderBook::add_market(OrderId id, Side side, Qty qty) {
    Result r;
    if (qty == 0) { r.reject = RejectReason::ZeroQty; return r; }
    if (index_.count(id)) { r.reject = RejectReason::DuplicateId; return r; }
    // A market order never rests: whatever cannot fill is dropped.
    r.filled = match(id, side, 0, qty, /*has_limit=*/false);
    return r;
}

void OrderBook::remove_order(Order* o) {
    Level* level = o->level;
    const Price price = level->price;
    const Side side = o->side;
    level->erase(o);
    index_.erase(o->id);
    pool_.destroy(o);
    if (level->count == 0) {
        if (side == Side::Buy) bids_.erase(price); else asks_.erase(price);
    }
}

Result OrderBook::cancel(OrderId id) {
    Result r;
    auto it = index_.find(id);
    if (it == index_.end()) { r.reject = RejectReason::UnknownId; return r; }
    remove_order(it->second);
    return r;
}

Result OrderBook::reduce(OrderId id, Qty new_qty) {
    Result r;
    auto it = index_.find(id);
    if (it == index_.end()) { r.reject = RejectReason::UnknownId; return r; }
    Order* o = it->second;
    if (new_qty == 0) { remove_order(o); return r; }
    if (new_qty >= o->qty) { r.reject = RejectReason::ZeroQty; return r; }  // only decreases allowed here
    o->level->total_qty -= (o->qty - new_qty);
    o->qty = new_qty;
    r.resting = new_qty;
    return r;
}

Result OrderBook::replace(OrderId id, Price new_price, Qty new_qty) {
    auto it = index_.find(id);
    if (it == index_.end()) return Result{RejectReason::UnknownId};
    if (new_qty == 0) return Result{RejectReason::ZeroQty};
    if (new_price <= 0) return Result{RejectReason::BadPrice};
    const Side side = it->second->side;
    remove_order(it->second);
    return add_limit(id, side, new_price, new_qty, Tif::GTC);
}

std::optional<Price> OrderBook::best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.begin()->first;
}

std::optional<Price> OrderBook::best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.begin()->first;
}

Depth OrderBook::depth(std::size_t levels) const {
    Depth d;
    for (auto it = bids_.begin(); it != bids_.end() && d.bids.size() < levels; ++it)
        d.bids.push_back({it->first, it->second.total_qty, it->second.count});
    for (auto it = asks_.begin(); it != asks_.end() && d.asks.size() < levels; ++it)
        d.asks.push_back({it->first, it->second.total_qty, it->second.count});
    return d;
}

}  // namespace lob
