#pragma once
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "lob/object_pool.hpp"
#include "lob/types.hpp"

namespace lob {

struct Level;

// A resting order. Orders at one price form an intrusive doubly linked list
// (prev/next live inside the order itself), so removing any order - e.g. on
// cancel - is O(1) once we have its pointer, with no extra allocation.
struct Order {
    OrderId id;
    Side side;
    Price price;
    Qty qty;  // remaining quantity
    Order* prev = nullptr;
    Order* next = nullptr;
    Level* level = nullptr;
};

// All resting orders at one price, oldest first (time priority).
struct Level {
    Price price = 0;
    Qty total_qty = 0;
    std::uint32_t count = 0;
    Order* head = nullptr;  // oldest - matched first
    Order* tail = nullptr;  // newest

    void push_back(Order* o) noexcept;
    void erase(Order* o) noexcept;
};

struct LevelView {
    Price price;
    Qty qty;
    std::uint32_t orders;
};

struct Depth {
    std::vector<LevelView> bids;  // best (highest) first
    std::vector<LevelView> asks;  // best (lowest) first
};

struct Result {
    RejectReason reject = RejectReason::None;
    Qty filled = 0;
    Qty resting = 0;  // quantity left on the book after this call
    bool ok() const { return reject == RejectReason::None; }
};

// Price-time priority limit order book for a single instrument.
//
//  * Bids are kept highest-price first, asks lowest-price first.
//  * Within a price level, the earliest order is filled first.
//  * Trades always print at the resting (maker) order's price.
//
// Complexities (L = number of distinct price levels, usually small):
//  add (no cross)   O(log L) to find/create the level, O(1) to append
//  cancel           O(1) average (hash lookup + unlink), plus O(log L) only
//                   when the level becomes empty and is erased
//  match            O(1) per order filled
//  best bid/ask     O(1)
class OrderBook {
public:
    using TradeSink = std::function<void(const Trade&)>;

    explicit OrderBook(TradeSink sink = {});

    Result add_limit(OrderId id, Side side, Price price, Qty qty, Tif tif = Tif::GTC);
    Result add_market(OrderId id, Side side, Qty qty);
    Result cancel(OrderId id);
    // Reduce an order's quantity in place. Keeps its time priority, which is
    // the rule on most real exchanges (an increase would lose priority).
    Result reduce(OrderId id, Qty new_qty);
    // Change price and/or quantity: cancel + new order, so priority is lost.
    Result replace(OrderId id, Price new_price, Qty new_qty);

    std::optional<Price> best_bid() const;
    std::optional<Price> best_ask() const;
    Depth depth(std::size_t levels) const;
    std::size_t order_count() const { return index_.size(); }
    bool contains(OrderId id) const { return index_.count(id) != 0; }

    void reserve(std::size_t orders);

private:
    template <typename Book>
    Qty match_against(Book& book, OrderId taker, Side taker_side, Price limit, Qty qty, bool has_limit);
    template <typename Book>
    Qty available(const Book& book, Side taker_side, Price limit, Qty want) const;
    Qty match(OrderId id, Side side, Price limit, Qty qty, bool has_limit);
    void rest(OrderId id, Side side, Price price, Qty qty);
    void remove_order(Order* o);

    std::map<Price, Level, std::greater<Price>> bids_;
    std::map<Price, Level, std::less<Price>> asks_;
    std::unordered_map<OrderId, Order*> index_;
    ObjectPool<Order> pool_;
    TradeSink sink_;
};

}  // namespace lob
