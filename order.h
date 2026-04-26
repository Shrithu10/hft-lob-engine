#pragma once
#include <cstdint>

// Each Order lives inside the MemoryPool slab; pointers are pool-relative,
// never heap-allocated after startup.
struct Order {
    uint64_t order_id;   // unique identifier
    uint64_t price;      // integer ticks (e.g. cents) — no FP latency
    uint32_t quantity;   // remaining shares / lots
    bool     is_buy;     // true = bid side, false = ask side
    uint8_t  _pad[3];    // keep prev/next on 8-byte boundary
    Order*   prev;       // DLL predecessor at same price level
    Order*   next;       // DLL successor  at same price level
};
// sizeof(Order) == 40 bytes on LP64.  Each fits within one cache line.
static_assert(sizeof(Order) == 40, "Order layout changed — audit padding");
