// Unit tests + a randomized differential test against a deliberately naive
// reference book. No external test framework, so the project builds anywhere
// with just a C++20 compiler.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>
#include <vector>

#include "lob/engine.hpp"
#include "lob/order_book.hpp"
#include "lob/protocol.hpp"
#include "lob/spsc_queue.hpp"

using namespace lob;

static int g_failed = 0, g_passed = 0;
#define CHECK(cond)                                                               \
    do {                                                                          \
        if (cond) ++g_passed;                                                     \
        else { ++g_failed; std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)
#define TEST(name) static void name(); struct name##_reg { name##_reg() { tests().push_back({#name, name}); } } name##_inst; static void name()

struct TestCase { const char* name; void (*fn)(); };
static std::vector<TestCase>& tests() { static std::vector<TestCase> t; return t; }

// ---------------------------------------------------------------- unit tests

TEST(resting_orders_set_best_prices) {
    OrderBook b;
    CHECK(b.add_limit(1, Side::Buy, 100, 10).resting == 10);
    CHECK(b.add_limit(2, Side::Buy, 101, 5).ok());
    CHECK(b.add_limit(3, Side::Sell, 105, 7).ok());
    CHECK(b.best_bid() == 101);
    CHECK(b.best_ask() == 105);
    CHECK(b.order_count() == 3);
}

TEST(crossing_order_trades_at_maker_price) {
    std::vector<Trade> trades;
    OrderBook b([&](const Trade& t) { trades.push_back(t); });
    b.add_limit(1, Side::Sell, 100, 10);
    auto r = b.add_limit(2, Side::Buy, 105, 4);  // willing to pay 105, gets 100
    CHECK(r.filled == 4 && r.resting == 0);
    CHECK(trades.size() == 1);
    CHECK(trades[0].price == 100 && trades[0].qty == 4 && trades[0].maker_id == 1);
    CHECK(b.best_ask() == 100);
    CHECK(b.depth(1).asks[0].qty == 6);
}

TEST(time_priority_within_level) {
    std::vector<Trade> trades;
    OrderBook b([&](const Trade& t) { trades.push_back(t); });
    b.add_limit(1, Side::Sell, 100, 5);
    b.add_limit(2, Side::Sell, 100, 5);
    b.add_limit(3, Side::Sell, 100, 5);
    b.add_limit(9, Side::Buy, 100, 7);
    CHECK(trades.size() == 2);
    CHECK(trades[0].maker_id == 1 && trades[0].qty == 5);
    CHECK(trades[1].maker_id == 2 && trades[1].qty == 2);
}

TEST(sweeps_multiple_levels_then_rests) {
    std::vector<Trade> trades;
    OrderBook b([&](const Trade& t) { trades.push_back(t); });
    b.add_limit(1, Side::Sell, 100, 5);
    b.add_limit(2, Side::Sell, 101, 5);
    b.add_limit(3, Side::Sell, 103, 5);
    auto r = b.add_limit(4, Side::Buy, 102, 20);
    CHECK(r.filled == 10 && r.resting == 10);
    CHECK(b.best_bid() == 102);
    CHECK(b.best_ask() == 103);
}

TEST(cancel_and_reject_paths) {
    OrderBook b;
    b.add_limit(1, Side::Buy, 100, 10);
    CHECK(b.add_limit(1, Side::Buy, 99, 1).reject == RejectReason::DuplicateId);
    CHECK(b.add_limit(2, Side::Buy, 99, 0).reject == RejectReason::ZeroQty);
    CHECK(b.add_limit(3, Side::Buy, 0, 1).reject == RejectReason::BadPrice);
    CHECK(b.cancel(1).ok());
    CHECK(b.cancel(1).reject == RejectReason::UnknownId);
    CHECK(!b.best_bid().has_value());
}

TEST(ioc_never_rests) {
    OrderBook b;
    b.add_limit(1, Side::Sell, 100, 3);
    auto r = b.add_limit(2, Side::Buy, 100, 10, Tif::IOC);
    CHECK(r.filled == 3 && r.resting == 0);
    CHECK(!b.contains(2));
    CHECK(!b.best_ask().has_value() && !b.best_bid().has_value());
}

TEST(fok_all_or_nothing) {
    OrderBook b;
    b.add_limit(1, Side::Sell, 100, 3);
    b.add_limit(2, Side::Sell, 101, 3);
    CHECK(b.add_limit(3, Side::Buy, 101, 7, Tif::FOK).reject == RejectReason::FokUnfillable);
    CHECK(b.depth(5).asks.size() == 2);  // untouched
    CHECK(b.add_limit(4, Side::Buy, 100, 4, Tif::FOK).reject == RejectReason::FokUnfillable);  // price limit
    auto r = b.add_limit(5, Side::Buy, 101, 6, Tif::FOK);
    CHECK(r.ok() && r.filled == 6);
    CHECK(!b.best_ask().has_value());
}

TEST(market_order_drops_unfilled_part) {
    OrderBook b;
    b.add_limit(1, Side::Buy, 100, 2);
    b.add_limit(2, Side::Buy, 98, 2);
    auto r = b.add_market(3, Side::Sell, 10);
    CHECK(r.filled == 4 && r.resting == 0);
    CHECK(b.order_count() == 0);
}

TEST(reduce_keeps_priority_replace_loses_it) {
    std::vector<Trade> trades;
    OrderBook b([&](const Trade& t) { trades.push_back(t); });
    b.add_limit(1, Side::Sell, 100, 5);
    b.add_limit(2, Side::Sell, 100, 5);
    CHECK(b.reduce(1, 2).ok());
    b.add_limit(9, Side::Buy, 100, 1);
    CHECK(trades.back().maker_id == 1);  // still first in line
    CHECK(b.replace(1, 100, 1).ok());    // now behind order 2
    b.add_limit(10, Side::Buy, 100, 1);
    CHECK(trades.back().maker_id == 2);
}

TEST(spsc_queue_preserves_order_across_threads) {
    SpscQueue<std::uint64_t> q(1024);
    constexpr std::uint64_t N = 2'000'000;
    std::thread producer([&] {
        for (std::uint64_t i = 0; i < N; ++i)
            while (!q.try_push(i)) {}
    });
    std::uint64_t expected = 0, v = 0;
    bool in_order = true;
    while (expected < N) {
        if (q.try_pop(v)) { in_order &= (v == expected); ++expected; }
    }
    producer.join();
    CHECK(in_order);
}

TEST(engine_round_trip) {
    Engine e(1024);
    e.start();
    e.submit({CmdType::Limit, Tif::GTC, Side::Sell, 7, 1, 100, 5});
    e.submit({CmdType::Limit, Tif::GTC, Side::Buy, 8, 2, 100, 5});
    std::vector<Event> evs;
    Event ev;
    while (evs.size() < 4) if (e.poll(ev)) evs.push_back(ev);  // ack, 2 fills, ack
    e.stop();
    CHECK(evs[0].type == EventType::Ack && evs[0].client == 7 && evs[0].qty == 5);
    CHECK(evs[1].type == EventType::Trade && evs[1].client == 8);
    CHECK(evs[2].type == EventType::Trade && evs[2].client == 7);  // maker routed to its owner
    CHECK(evs[3].type == EventType::Ack && evs[3].filled == 5);
}

TEST(protocol_parse_and_format) {
    auto c = proto::parse("LIMIT B 7 10050 25 IOC", 3);
    CHECK(c.has_value());
    CHECK(c->type == CmdType::Limit && c->side == Side::Buy && c->tif == Tif::IOC);
    CHECK(c->price == 10050 && c->qty == 25 && c->id == proto::global_id(3, 7));
    CHECK(!proto::parse("LIMIT X 7 1 1", 3).has_value());
    CHECK(!proto::parse("HELLO", 3).has_value());
    CHECK(proto::parse("CANCEL 7", 3)->id == proto::global_id(3, 7));
    Event e;
    e.type = EventType::Trade; e.id = proto::global_id(3, 7); e.side = Side::Sell; e.qty = 5; e.price = 101;
    CHECK(proto::format(e) == "FILL 7 S 5@101\n");
}

// --------------------------------------------- differential (fuzz) testing
// A slow but obviously-correct book: a flat vector scanned linearly.
struct NaiveBook {
    struct O { OrderId id; Side side; Price price; Qty qty; std::uint64_t seq; };
    std::vector<O> orders;
    std::uint64_t seq = 0;
    std::vector<Trade> trades;

    void add(OrderId id, Side side, Price price, Qty qty) {
        while (qty > 0) {
            int best = -1;
            for (int i = 0; i < (int)orders.size(); ++i) {
                const O& o = orders[i];
                if (o.side == side) continue;
                bool cross = side == Side::Buy ? o.price <= price : o.price >= price;
                if (!cross) continue;
                if (best < 0) { best = i; continue; }
                const O& b = orders[best];
                bool better = side == Side::Buy ? (o.price < b.price || (o.price == b.price && o.seq < b.seq))
                                                : (o.price > b.price || (o.price == b.price && o.seq < b.seq));
                if (better) best = i;
            }
            if (best < 0) break;
            Qty f = std::min(qty, orders[best].qty);
            trades.push_back({orders[best].id, id, side, orders[best].price, f, 0});
            qty -= f;
            orders[best].qty -= f;
            if (orders[best].qty == 0) orders.erase(orders.begin() + best);
        }
        if (qty > 0) orders.push_back({id, side, price, qty, seq++});
    }
    void cancel(OrderId id) {
        orders.erase(std::remove_if(orders.begin(), orders.end(), [&](const O& o) { return o.id == id; }), orders.end());
    }
};

TEST(randomized_matches_reference_model) {
    std::mt19937_64 rng(42);
    for (int round = 0; round < 20; ++round) {
        std::vector<Trade> fast_trades;
        OrderBook fast([&](const Trade& t) { fast_trades.push_back(t); });
        NaiveBook slow;
        std::vector<OrderId> live;
        OrderId next = 1;
        for (int step = 0; step < 3000; ++step) {
            if (!live.empty() && rng() % 4 == 0) {
                OrderId id = live[rng() % live.size()];
                fast.cancel(id);
                slow.cancel(id);
            } else {
                Side s = rng() % 2 ? Side::Buy : Side::Sell;
                Price p = 95 + Price(rng() % 11);
                Qty q = 1 + Qty(rng() % 20);
                fast.add_limit(next, s, p, q);
                slow.add(next, s, p, q);
                live.push_back(next++);
            }
        }
        bool same = fast_trades.size() == slow.trades.size();
        for (std::size_t i = 0; same && i < fast_trades.size(); ++i) {
            const Trade &a = fast_trades[i], &b = slow.trades[i];
            same = a.maker_id == b.maker_id && a.taker_id == b.taker_id && a.price == b.price && a.qty == b.qty;
        }
        CHECK(same);
        CHECK(fast.order_count() == slow.orders.size());
    }
}

int main() {
    for (auto& t : tests()) {
        int before = g_failed;
        t.fn();
        std::printf("%s %s\n", g_failed == before ? "[ ok ]" : "[FAIL]", t.name);
    }
    std::printf("\n%d checks passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
