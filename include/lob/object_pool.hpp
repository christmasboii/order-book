#pragma once
#include <cstddef>
#include <memory>
#include <new>
#include <vector>

namespace lob {

// Fixed-size object pool with an intrusive free list.
//
// Why: the hot path (add/cancel) would otherwise call new/delete for every
// order. A general-purpose allocator can take a lock, touch cold memory and
// has unpredictable latency. Here, allocation is "pop the free-list head" and
// release is "push onto the free-list head": O(1), no syscalls, and memory is
// reused while it is still warm in cache.
//
// Memory is grabbed in chunks so pointers stay stable (a std::vector<T> would
// move objects when it grows, invalidating every Order* we hand out).
template <typename T, std::size_t ChunkSize = 4096>
class ObjectPool {
    union Slot {
        Slot* next;
        alignas(T) unsigned char storage[sizeof(T)];
    };

public:
    ObjectPool() = default;
    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    template <typename... Args>
    T* create(Args&&... args) {
        if (!free_) grow();
        Slot* s = free_;
        free_ = s->next;
        ++live_;
        return ::new (static_cast<void*>(s->storage)) T{std::forward<Args>(args)...};
    }

    void destroy(T* p) noexcept {
        p->~T();
        Slot* s = reinterpret_cast<Slot*>(p);
        s->next = free_;
        free_ = s;
        --live_;
    }

    std::size_t live() const noexcept { return live_; }
    std::size_t capacity() const noexcept { return chunks_.size() * ChunkSize; }

    void reserve(std::size_t n) {
        while (capacity() < n) grow();
    }

private:
    void grow() {
        auto chunk = std::make_unique<Slot[]>(ChunkSize);
        // Thread the new slots onto the free list in address order.
        for (std::size_t i = 0; i < ChunkSize; ++i) {
            chunk[i].next = (i + 1 < ChunkSize) ? &chunk[i + 1] : free_;
        }
        free_ = &chunk[0];
        chunks_.push_back(std::move(chunk));
    }

    std::vector<std::unique_ptr<Slot[]>> chunks_;
    Slot* free_ = nullptr;
    std::size_t live_ = 0;
};

}  // namespace lob
