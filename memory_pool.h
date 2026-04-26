#pragma once
#include <cstddef>
#include <cassert>
#include "order.h"

// Pre-allocates POOL_SIZE Order objects in a contiguous slab at construction
// time (before order processing begins).  acquire()/release() are O(1) stack
// operations with zero dynamic allocation.
class MemoryPool {
public:
    static constexpr std::size_t POOL_SIZE = 1'000'000;

    MemoryPool() noexcept : top_(POOL_SIZE) {
        for (std::size_t i = 0; i < POOL_SIZE; ++i)
            free_stack_[i] = &storage_[i];
    }

    // Pop one Order off the free-list. O(1).
    [[nodiscard]] Order* acquire() noexcept {
        assert(top_ > 0 && "MemoryPool exhausted");
        Order* o      = free_stack_[--top_];
        o->prev       = nullptr;
        o->next       = nullptr;
        return o;
    }

    // Push a retired Order back onto the free-list. O(1).
    void release(Order* o) noexcept {
        assert(o != nullptr);
        assert(top_ < POOL_SIZE && "MemoryPool double-release or corruption");
        free_stack_[top_++] = o;
    }

    std::size_t available() const noexcept { return top_; }
    std::size_t in_use()    const noexcept { return POOL_SIZE - top_; }

private:
    // Contiguous slab — lives in BSS when declared as a global.
    // 1 M * 40 B = 40 MB of Order storage.
    alignas(64) Order  storage_[POOL_SIZE];

    // Free-list as a pointer stack.
    // 1 M * 8 B =  8 MB of stack entries.
    Order* free_stack_[POOL_SIZE];
    std::size_t top_;
};
