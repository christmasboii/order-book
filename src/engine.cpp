#include "lob/engine.hpp"

namespace lob {

Engine::Engine(std::size_t queue_capacity)
    : book_([this](const Trade& t) {
          // One trade produces a fill report for both sides.
          Event taker{EventType::Trade, RejectReason::None, t.taker_side, current_client_,
                      t.taker_id, t.maker_id, t.price, t.qty, 0};
          emit(taker);
          auto it = owner_.find(t.maker_id);
          const std::uint32_t maker_client = it == owner_.end() ? 0 : it->second;
          Event maker{EventType::Trade, RejectReason::None,
                      t.taker_side == Side::Buy ? Side::Sell : Side::Buy, maker_client,
                      t.maker_id, t.taker_id, t.price, t.qty, 0};
          emit(maker);
          if (t.maker_remaining == 0 && it != owner_.end()) owner_.erase(it);
      }),
      in_(queue_capacity),
      out_(queue_capacity) {
    book_.reserve(1 << 20);
    owner_.reserve(1 << 20);
}

Engine::~Engine() { stop(); }

void Engine::start() { thread_ = std::thread([this] { run(); }); }

void Engine::stop() {
    if (!thread_.joinable()) return;
    Command c;
    c.type = CmdType::Stop;
    while (!in_.try_push(c)) std::this_thread::yield();
    thread_.join();
}

void Engine::emit(const Event& e) {
    // Back-pressure: if the consumer is slow we spin rather than drop events.
    while (!out_.try_push(e)) std::this_thread::yield();
}

void Engine::run() {
    Command c;
    for (;;) {
        if (!in_.try_pop(c)) {
            // Busy-poll. A production engine pins this thread to an isolated
            // core and never yields; yielding keeps laptops and CI friendly.
            std::this_thread::yield();
            continue;
        }
        if (c.type == CmdType::Stop) return;
        current_client_ = c.client;

        Result r;
        switch (c.type) {
            case CmdType::Limit: r = book_.add_limit(c.id, c.side, c.price, c.qty, c.tif); break;
            case CmdType::Market: r = book_.add_market(c.id, c.side, c.qty); break;
            case CmdType::Cancel: r = book_.cancel(c.id); break;
            case CmdType::Replace: r = book_.replace(c.id, c.price, c.qty); break;
            case CmdType::Stop: break;
        }

        Event e;
        e.client = c.client;
        e.id = c.id;
        e.side = c.side;
        e.price = c.price;
        if (!r.ok()) {
            e.type = EventType::Reject;
            e.reason = r.reject;
        } else if (c.type == CmdType::Cancel) {
            e.type = EventType::Cancelled;
            owner_.erase(c.id);
        } else {
            e.type = EventType::Ack;
            e.qty = r.resting;
            e.filled = r.filled;
            if (r.resting > 0) owner_[c.id] = c.client; else owner_.erase(c.id);
        }
        emit(e);
        processed_.fetch_add(1, std::memory_order_relaxed);
    }
}

}  // namespace lob
