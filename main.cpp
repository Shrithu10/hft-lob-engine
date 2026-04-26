#include <chrono>
#include <cstdio>
#include <cstdint>
#include "limit_order_book.h"
#include "memory_pool.h"

// Declare as globals so the ~52 MB of static storage lands in the BSS
// segment — not on the stack, not on the heap.
static MemoryPool      g_pool;
static LimitOrderBook  g_book;

static void print_separator() { printf("─────────────────────────────────────────\n"); }

int main() {
    using Clock = std::chrono::high_resolution_clock;
    using NS    = std::chrono::nanoseconds;

    printf("\nHFT Matching Engine — Initialization Benchmark\n");
    print_separator();
    printf("Pool capacity : %zu orders  (~%zu MB slab)\n",
           MemoryPool::POOL_SIZE,
           MemoryPool::POOL_SIZE * sizeof(Order) / (1024 * 1024));
    printf("Price levels  : %llu per side  (bid + ask arrays)\n",
           static_cast<unsigned long long>(LimitOrderBook::MAX_PRICE_LEVELS));
    printf("Order size    : %zu bytes\n", sizeof(Order));
    printf("PriceLevel sz : %zu bytes\n", sizeof(PriceLevel));
    print_separator();

    // ── Benchmark: acquire + initialise + insert 100 000 orders ──────────
    constexpr int    N         = 100'000;
    constexpr uint64_t BASE_PRICE = 10'000; // $100.00 at 1-cent precision
    constexpr uint64_t SPREAD    = 1'000;   // 1000 price ticks around base

    auto noop = [](const Trade&) {};  // benchmark: orders don't cross
    auto t0   = Clock::now();

    for (int i = 0; i < N; ++i) {
        Order* o    = g_pool.acquire();
        o->order_id = static_cast<uint64_t>(i + 1);
        // Interleave buy/sell orders across a 1 000-tick spread (no crossing).
        o->is_buy   = (i & 1) == 0;
        o->price    = o->is_buy
                        ? BASE_PRICE - (i % SPREAD)          // bids below base
                        : BASE_PRICE + (i % SPREAD) + 1;     // asks above base
        o->quantity = 100u + static_cast<uint32_t>(i % 900); // 100–999 lots
        g_book.match_and_add(o, g_pool, noop);
    }

    auto t1      = Clock::now();
    auto total   = std::chrono::duration_cast<NS>(t1 - t0).count();
    auto per_ord = static_cast<double>(total) / N;
    auto tput    = static_cast<double>(N) / (static_cast<double>(total) * 1e-9);

    printf("\n[Benchmark] acquire + insert %d orders\n", N);
    print_separator();
    printf("  Total time     : %lld ns  (%.3f ms)\n",
           static_cast<long long>(total),
           static_cast<double>(total) / 1'000'000.0);
    printf("  Per-order      : %.2f ns\n", per_ord);
    printf("  Throughput     : %.0f orders/sec\n", tput);
    print_separator();
    printf("  Pool in-use    : %zu / %zu\n", g_pool.in_use(), MemoryPool::POOL_SIZE);
    printf("  Pool remaining : %zu\n", g_pool.available());
    printf("  Order map size : %zu\n", g_book.order_count());

    // Spot-check that best bid/ask are populated.
    printf("\n[Sanity]\n");
    printf("  Best bid price : %llu ticks\n",
           static_cast<unsigned long long>(g_book.best_bid_price()));
    printf("  Best ask price : %llu ticks\n",
           static_cast<unsigned long long>(g_book.best_ask_price()));

    PriceLevel* bb = g_book.best_bid_level();
    PriceLevel* ba = g_book.best_ask_level();
    if (bb) printf("  Best bid level : %u orders, %llu qty\n",
                   bb->order_count(),
                   static_cast<unsigned long long>(bb->total_quantity()));
    if (ba) printf("  Best ask level : %u orders, %llu qty\n",
                   ba->order_count(),
                   static_cast<unsigned long long>(ba->total_quantity()));

    printf("\nDone.\n\n");
    return 0;
}
