#pragma once
#include <atomic>
#include <cstddef>
#include <new>
#include <optional>
#include <type_traits>
#include <vector>

namespace lob {

// Lock-free single-producer / single-consumer ring buffer.
//
// Exactly one thread calls try_push and exactly one (other) thread calls
// try_pop. Under that rule no lock or CAS loop is needed: each index is
// written by only one thread, and acquire/release ordering makes the slot
// contents visible before the index that publishes them.
//
// Latency tricks used here:
//  * capacity is a power of two, so "index % capacity" is a single AND;
//  * head and tail sit on separate cache lines (alignas 64) so the producer
//    and consumer do not keep invalidating each other's line (false sharing);
//  * each side caches the other side's index and only re-reads the shared
//    atomic when the cached value says the queue looks full/empty. This cuts
//    cross-core cache traffic on the common path to almost nothing.
template <typename T>
class SpscQueue {
    static_assert(std::is_nothrow_copy_assignable_v<T> || std::is_nothrow_move_assignable_v<T>);
    static constexpr std::size_t kCacheLine = 64;

public:
    explicit SpscQueue(std::size_t capacity_pow2)
        : mask_(round_up(capacity_pow2) - 1), buf_(mask_ + 1) {}

    bool try_push(const T& v) noexcept {
        const std::size_t t = tail_.load(std::memory_order_relaxed);
        if (t - head_cache_ > mask_) {  // looks full: refresh our view of head
            head_cache_ = head_.load(std::memory_order_acquire);
            if (t - head_cache_ > mask_) return false;
        }
        buf_[t & mask_] = v;
        tail_.store(t + 1, std::memory_order_release);  // publish the slot
        return true;
    }

    bool try_pop(T& out) noexcept {
        const std::size_t h = head_.load(std::memory_order_relaxed);
        if (h == tail_cache_) {  // looks empty: refresh our view of tail
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (h == tail_cache_) return false;
        }
        out = buf_[h & mask_];
        head_.store(h + 1, std::memory_order_release);  // free the slot
        return true;
    }

    std::size_t capacity() const noexcept { return mask_ + 1; }

private:
    static std::size_t round_up(std::size_t n) {
        std::size_t p = 2;
        while (p < n) p <<= 1;
        return p;
    }

    const std::size_t mask_;
    std::vector<T> buf_;
    alignas(kCacheLine) std::atomic<std::size_t> head_{0};  // consumer-owned
    alignas(kCacheLine) std::size_t tail_cache_ = 0;        // consumer's copy of tail
    alignas(kCacheLine) std::atomic<std::size_t> tail_{0};  // producer-owned
    alignas(kCacheLine) std::size_t head_cache_ = 0;        // producer's copy of head
};

}  // namespace lob
