# HFT Limit Order Book Matching Engine

A limit order book (LOB) matching engine written from scratch in **C++17**, engineered for nanosecond-level deterministic latency. The engine pre-allocates all memory at startup, performs zero dynamic allocation during order processing, and resolves the best bid/ask in **exactly 3 hardware instructions** using a hierarchical occupancy bitmap.

Throughput: **~25 million orders/sec** at ~40 ns per order (`-O3 -march=native`, GCC 14).

---

## Architecture

### Memory Pool

Dynamic allocation (`new`, `malloc`) is banned during order processing — heap calls are non-deterministic and introduce latency spikes of hundreds of nanoseconds. Instead, the engine pre-allocates a **40 MB contiguous slab** of 1,000,000 `Order` objects into the BSS segment at startup.

```
┌──────────────────────────────────────────────┐
│              MemoryPool (BSS)                │
│  storage_[1 000 000 × Order]   ← 40 MB slab │
│  free_stack_[1 000 000]        ←  8 MB index │
│                                              │
│  acquire() → pop pointer  O(1)               │
│  release() → push pointer O(1)               │
└──────────────────────────────────────────────┘
```

`acquire()` and `release()` are single-increment/decrement pointer-stack operations with no branches beyond a debug assert.

### Order Book Layout

Each side (bid / ask) is an **array of Price Levels** indexed directly by price tick. An `Order` carries its own `prev` / `next` pointers, so insertion and removal from a price level are O(1) intrusive doubly-linked list operations — no node allocation required.

```
bid_levels_[price]  →  PriceLevel { head* → Order ↔ Order ↔ Order ← tail* }
ask_levels_[price]  →  PriceLevel { head* → Order ↔ Order ← tail* }
```

Order lookup for cancellation uses `std::unordered_map<order_id, Order*>`, pre-sized to pool capacity to eliminate rehashing.

| Operation | Complexity |
|---|---|
| Add order | O(1) |
| Cancel order | O(1) |
| Best bid / ask | O(1) |
| Match / partial fill | O(fills) |

### 3-Tier Occupancy Bitmap — O(1) Level Resolution

**The problem:** when a trade wipes a price level completely empty, the engine must find the next active level. A naïve linear scan across 65,536 `PriceLevel` objects is O(N) and destroys deterministic latency.

**The solution:** a three-tier hierarchical bitmap that maps every price level to a single bit. Finding the next active level is reduced to **3 hardware LZCNT / TZCNT instructions** — no branches, no cache lines touched for price-level memory.

```
L2  [1 × u64]       bit w  ↔  L1[w] != 0             (1 word,  8 B)
L1  [16 × u64]      bit b  ↔  L0[w·64+b] != 0         (16 words, 128 B)
L0  [1024 × u64]    bit b  ↔  price (w·64+b) occupied  (1024 words, 8 KB)
```

Best bid resolution (highest occupied price):
```cpp
// Step 1 — highest non-zero L1 group
uint64_t l1w = 63 - __builtin_clzll(bid_l2_);
// Step 2 — highest non-zero L0 word in that group
uint64_t l0w = l1w * 64 + (63 - __builtin_clzll(bid_l1_[l1w]));
// Step 3 — highest occupied price in that word
best_bid_    = l0w * 64 + (63 - __builtin_clzll(bid_l0_[l0w]));
```

Best ask resolution is symmetric using `__builtin_ctzll` (count trailing zeros) to find the lowest set bit.

---

## Benchmarks

Compiled with `g++ -std=c++17 -O3 -march=native`, GCC 14.3 inside a `gcc:14` Docker container.

| Metric | Result |
|---|---|
| Throughput | ~25,000,000 orders / sec |
| Insertion latency | ~40 ns / order |
| Test suite — before bitmap | 87 µs |
| Test suite — after bitmap | 19 µs (**4.6× faster**) |
| Memory leaks | **0 bytes** (strict pool reclamation verified per-test) |

The test suite exercises exact matches, partial fills, price-time priority, and mid-list cancellations, verifying pool reclamation after every scenario.

---

## Project Structure

```
.
├── order.h              # Order struct — 40 bytes, static_assert guarded
├── memory_pool.h        # Pre-allocated slab, O(1) free-list stack
├── price_level.h        # Intrusive DLL per price, O(1) add/remove
├── limit_order_book.h   # LOB + 3-tier bitmap + matching logic
├── main.cpp             # Throughput benchmark (100k orders)
├── test_engine.cpp      # Unit tests — zero external dependencies
└── Makefile             # -O3 -march=native build
```

---

## Quick Start

No native C++ toolchain needed. Requires [Docker](https://www.docker.com/).

```bash
# Clone
git clone https://github.com/Shrithu10/hft-lob-engine.git
cd hft-lob-engine

# Build both binaries
docker run --rm -v "$PWD:/hft" -w /hft gcc:14 make all

# Run throughput benchmark
docker run --rm -v "$PWD:/hft" -w /hft gcc:14 ./hft_engine

# Run test suite
docker run --rm -v "$PWD:/hft" -w /hft gcc:14 ./test_engine
```

Or use the Makefile targets directly inside the container:

```bash
docker run --rm -v "$PWD:/hft" -w /hft gcc:14 bash -c "make test"
```

---

## Engineering Constraints

| Constraint | Implementation |
|---|---|
| Zero dependencies | C++17 standard library only |
| Zero dynamic allocation (during order processing) | Custom memory pool, BSS slab |
| O(1) all core operations | Price array + intrusive DLL + hash map |
| Integer pricing | `uint64_t` ticks — no floating-point in the hot path |
| Strict O(1) level scan | 3-tier bitmap + `__builtin_clzll` / `__builtin_ctzll` |
