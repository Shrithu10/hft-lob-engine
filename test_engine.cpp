#include <cstdio>
#include <chrono>
#include <cstdint>
#include "limit_order_book.h"
#include "memory_pool.h"

// ─── Lightweight harness ──────────────────────────────────────────────────────
static int g_run = 0, g_passed = 0;

#define EXPECT(cond) \
    do { \
        if (!(cond)) { \
            printf("    assertion failed at line %d: %s\n", __LINE__, #cond); \
            return false; \
        } \
    } while (0)

#define RUN(fn) \
    do { \
        ++g_run; \
        bool _r = fn(); \
        printf("  [%s] %s\n", _r ? "PASS" : "FAIL", #fn); \
        if (_r) ++g_passed; \
    } while (0)

// ─── Shared globals (BSS — no heap) ──────────────────────────────────────────
static MemoryPool     g_pool;
static LimitOrderBook g_book;

// Helper: acquire + populate an order from the pool.
static Order* make_order(uint64_t id, uint64_t price, uint32_t qty, bool is_buy) {
    Order* o  = g_pool.acquire();
    o->order_id = id;
    o->price    = price;
    o->quantity = qty;
    o->is_buy   = is_buy;
    return o;
}

// ─── TEST 1 — Exact Match ─────────────────────────────────────────────────────
// A bid and an ask at the same price and same quantity must fully fill each
// other.  After the match: no orders remain in the book, and the pool must
// show both objects reclaimed (no leak).
static bool test_exact_match() {
    const std::size_t pool_before = g_pool.available();

    Trade recorded{};
    int   fills = 0;
    auto  on_trade = [&](const Trade& t) { recorded = t; ++fills; };

    // Resting bid at 10 000, qty 100.
    Order* bid = make_order(1, 10'000, 100, true);
    g_book.match_and_add(bid, g_pool, on_trade); // no ask yet → rests

    // Aggressive ask at same price, same qty.
    Order* ask = make_order(2, 10'000, 100, false);
    g_book.match_and_add(ask, g_pool, on_trade); // crosses bid

    EXPECT(fills == 1);
    EXPECT(recorded.quantity == 100);
    EXPECT(recorded.price    == 10'000);
    EXPECT(recorded.maker_id == 1);   // bid was resting (passive)
    EXPECT(recorded.taker_id == 2);   // ask was aggressive

    EXPECT(g_book.order_count()   == 0);
    EXPECT(g_book.best_bid_level() == nullptr);
    EXPECT(g_book.best_ask_level() == nullptr);

    // Both Order objects must have been returned to the pool.
    EXPECT(g_pool.available() == pool_before);
    return true;
}

// ─── TEST 2 — Partial Fill ────────────────────────────────────────────────────
// Bid 100 qty meets ask 40 qty.  Trade of 40 executes.  Ask is destroyed.
// Bid survives in the book with its quantity mutated to 60.
static bool test_partial_fill() {
    const std::size_t pool_before = g_pool.available();

    Trade recorded{};
    int   fills = 0;
    auto  on_trade = [&](const Trade& t) { recorded = t; ++fills; };

    // Resting bid qty 100.
    Order* bid = make_order(10, 20'000, 100, true);
    g_book.match_and_add(bid, g_pool, on_trade);

    // Aggressive ask qty 40 — partial fill.
    Order* ask = make_order(11, 20'000, 40, false);
    g_book.match_and_add(ask, g_pool, on_trade);

    EXPECT(fills == 1);
    EXPECT(recorded.quantity == 40);
    EXPECT(recorded.maker_id == 10);  // bid is passive
    EXPECT(recorded.taker_id == 11);

    // Ask fully consumed — only bid remains in the book.
    EXPECT(g_book.order_count() == 1);

    // Bid must still be reachable via best_bid_level and carry qty 60.
    PriceLevel* lvl = g_book.best_bid_level();
    EXPECT(lvl != nullptr);
    EXPECT(lvl->front() != nullptr);
    EXPECT(lvl->front()->order_id == 10);
    EXPECT(lvl->front()->quantity == 60);  // mutated in-place

    // Pool: ask object released, bid object still in book.
    EXPECT(g_pool.available() == pool_before - 1);

    // Cleanup: cancel the remaining bid and release it.
    Order* out = nullptr;
    EXPECT(g_book.cancel_order(10, out));
    g_pool.release(out);

    EXPECT(g_pool.available() == pool_before);
    EXPECT(g_book.order_count() == 0);
    return true;
}

// ─── TEST 3 — Price-Time Priority ─────────────────────────────────────────────
// Two bids at the same price inserted sequentially.  A market (aggressive) ask
// must fill the FIRST bid (the one with the earlier arrival time), not the
// second.
static bool test_price_time_priority() {
    const std::size_t pool_before = g_pool.available();

    Trade recorded{};
    auto on_trade = [&](const Trade& t) { recorded = t; };

    // bid_first arrives before bid_second — same price, same qty.
    Order* bid_first  = make_order(20, 15'000, 100, true);
    Order* bid_second = make_order(21, 15'000, 100, true);
    g_book.match_and_add(bid_first,  g_pool, on_trade);
    g_book.match_and_add(bid_second, g_pool, on_trade);

    EXPECT(g_book.order_count() == 2);

    // Aggressive ask qty 100 — should fill against bid_first (time priority).
    Order* ask = make_order(22, 15'000, 100, false);
    g_book.match_and_add(ask, g_pool, on_trade);

    EXPECT(recorded.maker_id == 20);  // first bid was filled
    EXPECT(recorded.quantity == 100);

    // bid_second must still be resting in the book untouched.
    EXPECT(g_book.order_count() == 1);
    PriceLevel* lvl = g_book.best_bid_level();
    EXPECT(lvl != nullptr);
    EXPECT(lvl->front()->order_id == 21);
    EXPECT(lvl->front()->quantity == 100); // untouched

    // Cleanup.
    Order* out = nullptr;
    EXPECT(g_book.cancel_order(21, out));
    g_pool.release(out);

    EXPECT(g_pool.available() == pool_before);
    EXPECT(g_book.order_count() == 0);
    return true;
}

// ─── TEST 4 — Order Cancellation ─────────────────────────────────────────────
// Insert three orders at the same price level so the middle one sits between
// two neighbours.  Cancel the MIDDLE order and verify:
//   (a) the DLL is patched: head → tail skip over the cancelled node
//   (b) the order_map no longer contains the cancelled ID
//   (c) the Order object is returned to the pool (no leak)
static bool test_order_cancellation() {
    const std::size_t pool_before = g_pool.available();

    auto noop = [](const Trade&) {};

    Order* o1 = make_order(30, 5'000, 50, true);
    Order* o2 = make_order(31, 5'000, 60, true);
    Order* o3 = make_order(32, 5'000, 70, true);

    g_book.match_and_add(o1, g_pool, noop);
    g_book.match_and_add(o2, g_pool, noop);
    g_book.match_and_add(o3, g_pool, noop);

    EXPECT(g_book.order_count() == 3);

    PriceLevel* lvl = g_book.best_bid_level();
    EXPECT(lvl != nullptr);
    EXPECT(lvl->order_count()    == 3);
    EXPECT(lvl->front()->order_id == 30); // o1 at head

    // Cancel the middle node (o2).
    Order* cancelled = nullptr;
    EXPECT(g_book.cancel_order(31, cancelled));
    EXPECT(cancelled != nullptr);
    EXPECT(cancelled->order_id == 31);

    // DLL must now be o1 ↔ o3 with correct linkage.
    EXPECT(lvl->order_count()    == 2);
    EXPECT(lvl->front()->order_id == 30);          // head still o1
    EXPECT(lvl->front()->next->order_id == 32);    // o1.next skips to o3
    EXPECT(lvl->front()->next->prev->order_id == 30); // o3.prev back to o1

    // order_map must not contain the cancelled ID.
    Order* lookup = nullptr;
    EXPECT(!g_book.cancel_order(31, lookup)); // second cancel must fail

    // Release the cancelled order back to the pool.
    g_pool.release(cancelled);

    // Pool: only o1 and o3 are outstanding.
    EXPECT(g_pool.available() == pool_before - 2);

    // Cleanup: cancel remaining two orders.
    Order* r1 = nullptr; Order* r3 = nullptr;
    EXPECT(g_book.cancel_order(30, r1)); g_pool.release(r1);
    EXPECT(g_book.cancel_order(32, r3)); g_pool.release(r3);

    EXPECT(g_pool.available() == pool_before);
    EXPECT(g_book.order_count() == 0);
    return true;
}

// ─── Entry point ─────────────────────────────────────────────────────────────
int main() {
    using Clock = std::chrono::high_resolution_clock;
    using NS    = std::chrono::nanoseconds;

    printf("\nHFT Engine — Test Suite\n");
    printf("════════════════════════════════════════\n");

    auto t0 = Clock::now();

    RUN(test_exact_match);
    RUN(test_partial_fill);
    RUN(test_price_time_priority);
    RUN(test_order_cancellation);

    auto t1 = Clock::now();
    auto ns  = std::chrono::duration_cast<NS>(t1 - t0).count();

    printf("════════════════════════════════════════\n");
    printf("Result : %d / %d passed\n", g_passed, g_run);
    printf("Time   : %lld ns  (%.3f ms)\n",
           static_cast<long long>(ns),
           static_cast<double>(ns) / 1'000'000.0);
    printf("\n");

    return (g_passed == g_run) ? 0 : 1;
}
