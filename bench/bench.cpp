// Latency and throughput benchmark.
//
// 1. Book-only: replays a synthetic order flow (adds clustered around a mid
//    price, ~30% cancels, some aggressive orders that cross) and times every
//    single operation with a steady clock, reporting percentiles.
// 2. Engine: pushes the same flow through the SPSC queue into the matching
//    thread and measures end-to-end throughput.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <random>
#include <thread>
#include <vector>

#include "lob/engine.hpp"
#include "lob/order_book.hpp"

using namespace lob;
using Clock = std::chrono::steady_clock;

struct Op { bool cancel; OrderId id; Side side; Price price; Qty qty; };

static std::vector<Op> make_flow(std::size_t n, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::normal_distribution<double> offset(0.0, 8.0);
    std::vector<Op> ops;
    ops.reserve(n);
    std::vector<OrderId> live;
    OrderId next = 1;
    const Price mid = 10'000;
    for (std::size_t i = 0; i < n; ++i) {
        if (!live.empty() && rng() % 10 < 3) {
            std::size_t k = rng() % live.size();
            ops.push_back({true, live[k], Side::Buy, 0, 0});
            live[k] = live.back();
            live.pop_back();
        } else {
            Side s = rng() % 2 ? Side::Buy : Side::Sell;
            // Mostly passive orders on our own side of mid, sometimes aggressive.
            double o = std::abs(offset(rng));
            if (rng() % 10 == 0) o = -o;  // crosses the spread
            Price p = s == Side::Buy ? mid - Price(o) : mid + Price(o);
            ops.push_back({false, next, s, std::max<Price>(1, p), Qty(1 + rng() % 100)});
            live.push_back(next++);
        }
    }
    return ops;
}

int main(int argc, char** argv) {
    const std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 2'000'000;
    auto ops = make_flow(n, 7);

    // ---- 1. per-operation latency on the book alone
    std::uint64_t trades = 0;
    OrderBook book([&](const Trade&) { ++trades; });
    book.reserve(n);
    std::vector<std::uint32_t> lat;
    lat.reserve(n);
    auto t0 = Clock::now();
    for (const Op& op : ops) {
        auto a = Clock::now();
        if (op.cancel) book.cancel(op.id);
        else book.add_limit(op.id, op.side, op.price, op.qty);
        auto b = Clock::now();
        lat.push_back(std::uint32_t(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count()));
    }
    double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    std::sort(lat.begin(), lat.end());
    auto pct = [&](double p) { return lat[std::min(lat.size() - 1, std::size_t(p * lat.size()))]; };

    std::printf("Order book, %zu operations (%llu trades)\n", n, (unsigned long long)trades);
    std::printf("  throughput : %.2f M ops/s (includes timer overhead)\n", n / secs / 1e6);
    std::printf("  latency ns : p50 %u | p90 %u | p99 %u | p99.9 %u | max %u\n",
                pct(0.50), pct(0.90), pct(0.99), pct(0.999), lat.back());

    // ---- 2. end to end through the SPSC queue and matching thread
    Engine engine(1 << 16);
    engine.start();
    std::uint64_t events = 0;
    std::atomic<bool> done{false};
    std::thread drain([&] {
        Event e;
        for (;;) {
            if (engine.poll(e)) ++events;
            else if (done.load(std::memory_order_acquire)) break;
        }
    });
    auto t1 = Clock::now();
    for (const Op& op : ops) {
        Command c;
        c.type = op.cancel ? CmdType::Cancel : CmdType::Limit;
        c.id = op.id; c.side = op.side; c.price = op.price; c.qty = op.qty;
        while (!engine.submit(c)) {}
    }
    while (engine.processed() < n) {}
    double secs2 = std::chrono::duration<double>(Clock::now() - t1).count();
    engine.stop();
    done.store(true, std::memory_order_release);
    drain.join();
    std::printf("Engine (producer -> SPSC -> matcher -> SPSC -> consumer)\n");
    std::printf("  throughput : %.2f M orders/s, %llu events out\n", n / secs2 / 1e6, (unsigned long long)events);
    return 0;
}
