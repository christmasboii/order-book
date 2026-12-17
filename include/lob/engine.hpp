#pragma once
#include <atomic>
#include <thread>

#include "lob/order_book.hpp"
#include "lob/spsc_queue.hpp"

namespace lob {

enum class CmdType : std::uint8_t { Limit, Market, Cancel, Replace, Stop };

// Fixed-size, trivially copyable messages so they can live in the ring
// buffer without heap allocation.
struct Command {
    CmdType type = CmdType::Stop;
    Tif tif = Tif::GTC;
    Side side = Side::Buy;
    std::uint32_t client = 0;  // who sent it (used by the TCP server to route replies)
    OrderId id = 0;
    Price price = 0;
    Qty qty = 0;
};

enum class EventType : std::uint8_t { Ack, Reject, Trade, Cancelled };

struct Event {
    EventType type = EventType::Ack;
    RejectReason reason = RejectReason::None;
    Side side = Side::Buy;
    std::uint32_t client = 0;
    OrderId id = 0;        // the order this event is about (taker for trades)
    OrderId maker_id = 0;  // trades only
    Price price = 0;
    Qty qty = 0;           // ack: resting qty; trade: fill qty
    Qty filled = 0;        // ack: filled qty
};

// Runs the order book on its own thread.
//
// Producer thread(s) -> [inbound SPSC] -> matching thread -> [outbound SPSC] -> consumer
//
// The book itself is single-threaded on purpose: matching must be sequential
// to be fair (price-time priority), and keeping it on one pinned thread means
// no locks inside the book at all. Real exchanges do the same.
class Engine {
public:
    explicit Engine(std::size_t queue_capacity = 1 << 16);
    ~Engine();

    void start();
    void stop();  // sends Stop and joins

    // Called from exactly one producer thread.
    bool submit(const Command& c) { return in_.try_push(c); }
    // Called from exactly one consumer thread.
    bool poll(Event& e) { return out_.try_pop(e); }

    std::uint64_t processed() const { return processed_.load(std::memory_order_relaxed); }

private:
    void run();
    void emit(const Event& e);

    OrderBook book_;
    SpscQueue<Command> in_;
    SpscQueue<Event> out_;
    std::thread thread_;
    std::atomic<std::uint64_t> processed_{0};
    std::uint32_t current_client_ = 0;
    std::unordered_map<OrderId, std::uint32_t> owner_;  // order id -> client, to route maker fills
};

}  // namespace lob
