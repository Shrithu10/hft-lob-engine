#pragma once
#include <cstdint>
#include "order.h"

// Doubly-linked list of orders at a single price, maintained in FIFO arrival
// order (time priority).  All operations are O(1) because the Order struct
// carries its own prev/next pointers — no node allocation needed.
class PriceLevel {
public:
    PriceLevel() noexcept
        : head_(nullptr), tail_(nullptr),
          order_count_(0), total_quantity_(0) {}

    // Append to tail — preserves time priority. O(1).
    void add_order(Order* o) noexcept {
        o->prev = tail_;
        o->next = nullptr;
        if (tail_) tail_->next = o;
        else       head_       = o;
        tail_ = o;
        ++order_count_;
        total_quantity_ += o->quantity;
    }

    // Unlink from any position using embedded pointers. O(1).
    void remove_order(Order* o) noexcept {
        if (o->prev) o->prev->next = o->next;
        else         head_         = o->next;

        if (o->next) o->next->prev = o->prev;
        else         tail_         = o->prev;

        o->prev = nullptr;
        o->next = nullptr;
        --order_count_;
        total_quantity_ -= o->quantity;
    }

    Order*   front()          const noexcept { return head_; }
    bool     empty()          const noexcept { return head_ == nullptr; }
    uint32_t order_count()    const noexcept { return order_count_; }
    uint64_t total_quantity() const noexcept { return total_quantity_; }

private:
    Order*   head_;
    Order*   tail_;
    uint32_t order_count_;
    uint32_t _pad;           // align total_quantity_ to 8 bytes
    uint64_t total_quantity_;
};
// sizeof(PriceLevel) == 32 bytes — two per cache line.
static_assert(sizeof(PriceLevel) == 32, "PriceLevel layout changed");
