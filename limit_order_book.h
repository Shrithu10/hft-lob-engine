#pragma once
#include <cstdint>
#include <algorithm>
#include <unordered_map>
#include <cassert>
#include "price_level.h"
#include "memory_pool.h"

struct Trade {
    uint64_t price;      // execution price (maker's resting price)
    uint32_t quantity;   // shares exchanged
    uint64_t maker_id;   // passive (resting) order
    uint64_t taker_id;   // aggressive (incoming) order
};

// Three-level occupancy bitmap eliminates all linear scans.
//
// Layout (per side, bids and asks are symmetric):
//
//   L0  [L0_WORDS × u64]   bit b in word w  ↔  price (w·64+b) has ≥1 order
//   L1  [L1_WORDS × u64]   bit b in word w  ↔  L0[w·64+b] != 0
//   L2  [        1 × u64]  bit w            ↔  L1[w]       != 0
//
//   MAX_PRICE_LEVELS = 65 536  →  L0=1024 words, L1=16 words, L2=1 word
//   Storage per side: (1024 + 16 + 1) × 8 B = 8 328 B  (~8.1 KB)
//   Total bitmap overhead: ~16.6 KB
//
// scan_down_bid / scan_up_ask: exactly 3 hardware LZCNT or TZCNT instructions,
// no branches (beyond the empty-book guard), no cache lines touched for price
// levels — strict O(1) regardless of price range or order distribution.
class LimitOrderBook {
public:
    static constexpr uint64_t MAX_PRICE_LEVELS = 1u << 16; // 65 536

private:
    static constexpr uint64_t L0_WORDS = MAX_PRICE_LEVELS / 64; // 1 024
    static constexpr uint64_t L1_WORDS = L0_WORDS          / 64; //    16

public:
    explicit LimitOrderBook(std::size_t expected_orders = MemoryPool::POOL_SIZE) {
        order_map_.reserve(expected_orders);
        // In-class initializers zero all bitmap words; constructor only reserves map.
    }

    // ── Matching + placement ──────────────────────────────────────────────────

    template<typename TradeCallback>
    void match_and_add(Order* incoming, MemoryPool& pool, TradeCallback&& cb) {
        assert(incoming->price > 0 && incoming->price < MAX_PRICE_LEVELS - 1);

        if (incoming->is_buy) {
            while (incoming->quantity > 0) {
                if (ask_levels_[best_ask_].empty()) break;
                if (best_ask_ > incoming->price)   break;

                Order*   passive = ask_levels_[best_ask_].front();
                uint32_t fill    = std::min(incoming->quantity, passive->quantity);

                cb(Trade{passive->price, fill, passive->order_id, incoming->order_id});
                incoming->quantity -= fill;
                passive->quantity  -= fill;

                if (passive->quantity == 0) {
                    ask_levels_[best_ask_].remove_order(passive);
                    order_map_.erase(passive->order_id);
                    pool.release(passive);
                    if (ask_levels_[best_ask_].empty()) {
                        mark_ask_vacant(best_ask_); // clear bitmap bit
                        scan_up_ask();              // O(1): 3 TZCNT instructions
                    }
                }
            }
        } else {
            while (incoming->quantity > 0) {
                if (bid_levels_[best_bid_].empty()) break;
                if (best_bid_ < incoming->price)    break;

                Order*   passive = bid_levels_[best_bid_].front();
                uint32_t fill    = std::min(incoming->quantity, passive->quantity);

                cb(Trade{passive->price, fill, passive->order_id, incoming->order_id});
                incoming->quantity -= fill;
                passive->quantity  -= fill;

                if (passive->quantity == 0) {
                    bid_levels_[best_bid_].remove_order(passive);
                    order_map_.erase(passive->order_id);
                    pool.release(passive);
                    if (bid_levels_[best_bid_].empty()) {
                        mark_bid_vacant(best_bid_); // clear bitmap bit
                        scan_down_bid();             // O(1): 3 LZCNT instructions
                    }
                }
            }
        }

        if (incoming->quantity > 0) rest_order(incoming);
        else                        pool.release(incoming);
    }

    // ── Cancellation ──────────────────────────────────────────────────────────

    bool cancel_order(uint64_t order_id, Order*& out_order) noexcept {
        auto it = order_map_.find(order_id);
        if (it == order_map_.end()) { out_order = nullptr; return false; }

        Order* o = it->second;
        if (o->is_buy) {
            bid_levels_[o->price].remove_order(o);
            if (bid_levels_[o->price].empty()) {
                mark_bid_vacant(o->price);
                if (o->price == best_bid_) scan_down_bid();
            }
        } else {
            ask_levels_[o->price].remove_order(o);
            if (ask_levels_[o->price].empty()) {
                mark_ask_vacant(o->price);
                if (o->price == best_ask_) scan_up_ask();
            }
        }
        order_map_.erase(it);
        out_order = o;
        return true;
    }

    // ── Queries (all O(1)) ────────────────────────────────────────────────────

    PriceLevel* best_bid_level() noexcept {
        return bid_levels_[best_bid_].empty() ? nullptr : &bid_levels_[best_bid_];
    }
    PriceLevel* best_ask_level() noexcept {
        return ask_levels_[best_ask_].empty() ? nullptr : &ask_levels_[best_ask_];
    }
    uint64_t    best_bid_price()  const noexcept { return best_bid_; }
    uint64_t    best_ask_price()  const noexcept { return best_ask_; }
    std::size_t order_count()     const noexcept { return order_map_.size(); }

private:
    // ── Bitmap helpers ────────────────────────────────────────────────────────
    //
    // Each helper touches at most 3 words (L0, L1, L2).  The cascade only
    // propagates when a word goes from non-zero → zero (vacant) or zero →
    // non-zero (occupied), which is rare in practice.

    void mark_bid_occupied(uint64_t price) noexcept {
        const uint64_t l0w      = price >> 6;           // which L0 word
        const bool     l0_empty = (bid_l0_[l0w] == 0); // was L0 word empty?
        bid_l0_[l0w] |= 1ULL << (price & 63);           // set price bit in L0
        if (l0_empty) {                                  // first order in this L0 word
            const uint64_t l1w      = l0w >> 6;
            const bool     l1_empty = (bid_l1_[l1w] == 0);
            bid_l1_[l1w] |= 1ULL << (l0w & 63);         // set L0-word bit in L1
            if (l1_empty) bid_l2_ |= 1ULL << l1w;       // set L1-word bit in L2
        }
    }

    void mark_bid_vacant(uint64_t price) noexcept {
        const uint64_t l0w = price >> 6;
        bid_l0_[l0w] &= ~(1ULL << (price & 63));        // clear price bit in L0
        if (bid_l0_[l0w] == 0) {                        // L0 word now empty
            const uint64_t l1w = l0w >> 6;
            bid_l1_[l1w] &= ~(1ULL << (l0w & 63));      // clear L0-word bit in L1
            if (bid_l1_[l1w] == 0) bid_l2_ &= ~(1ULL << l1w); // clear in L2
        }
    }

    void mark_ask_occupied(uint64_t price) noexcept {
        const uint64_t l0w      = price >> 6;
        const bool     l0_empty = (ask_l0_[l0w] == 0);
        ask_l0_[l0w] |= 1ULL << (price & 63);
        if (l0_empty) {
            const uint64_t l1w      = l0w >> 6;
            const bool     l1_empty = (ask_l1_[l1w] == 0);
            ask_l1_[l1w] |= 1ULL << (l0w & 63);
            if (l1_empty) ask_l2_ |= 1ULL << l1w;
        }
    }

    void mark_ask_vacant(uint64_t price) noexcept {
        const uint64_t l0w = price >> 6;
        ask_l0_[l0w] &= ~(1ULL << (price & 63));
        if (ask_l0_[l0w] == 0) {
            const uint64_t l1w = l0w >> 6;
            ask_l1_[l1w] &= ~(1ULL << (l0w & 63));
            if (ask_l1_[l1w] == 0) ask_l2_ &= ~(1ULL << l1w);
        }
    }

    // ── O(1) best-price scan — 3 hardware bit instructions ───────────────────
    //
    // scan_down_bid: find highest set bit across all of bid_l0_[].
    //   Step 1 — highest non-zero L1 word:  63 - LZCNT(bid_l2_)
    //   Step 2 — highest non-zero L0 word:  l1w·64 + 63 - LZCNT(bid_l1_[l1w])
    //   Step 3 — highest set price bit:     l0w·64 + 63 - LZCNT(bid_l0_[l0w])
    //
    // scan_up_ask: find lowest set bit — symmetric with TZCNT.

    void scan_down_bid() noexcept {
        if (__builtin_expect(bid_l2_ == 0, 0)) { best_bid_ = 0; return; }
        const uint64_t l1w = 63 - __builtin_clzll(bid_l2_);
        const uint64_t l0w = l1w * 64 + (63 - __builtin_clzll(bid_l1_[l1w]));
        best_bid_           = l0w * 64 + (63 - __builtin_clzll(bid_l0_[l0w]));
    }

    void scan_up_ask() noexcept {
        if (__builtin_expect(ask_l2_ == 0, 0)) { best_ask_ = MAX_PRICE_LEVELS - 1; return; }
        const uint64_t l1w = __builtin_ctzll(ask_l2_);
        const uint64_t l0w = l1w * 64 + __builtin_ctzll(ask_l1_[l1w]);
        best_ask_           = l0w * 64 + __builtin_ctzll(ask_l0_[l0w]);
    }

    // ── Rest a non-crossing order ─────────────────────────────────────────────

    void rest_order(Order* o) noexcept {
        PriceLevel& lvl      = o->is_buy ? bid_levels_[o->price] : ask_levels_[o->price];
        const bool  was_empty = lvl.empty();
        lvl.add_order(o);
        order_map_.emplace(o->order_id, o);
        if (o->is_buy) {
            if (was_empty) mark_bid_occupied(o->price); // set bitmap bit (if first order here)
            if (o->price > best_bid_) best_bid_ = o->price;
        } else {
            if (was_empty) mark_ask_occupied(o->price);
            if (o->price < best_ask_) best_ask_ = o->price;
        }
    }

    // ── Data members ──────────────────────────────────────────────────────────

    // Price-level DLLs: 65 536 × 32 B × 2 sides ≈ 4 MB (BSS)
    alignas(64) PriceLevel bid_levels_[MAX_PRICE_LEVELS];
    alignas(64) PriceLevel ask_levels_[MAX_PRICE_LEVELS];

    // Three-level occupancy bitmaps (~16.6 KB total, zero-initialised)
    alignas(64) uint64_t bid_l0_[L0_WORDS] = {}; // 8 KB
    alignas(64) uint64_t ask_l0_[L0_WORDS] = {}; // 8 KB
               uint64_t bid_l1_[L1_WORDS]  = {}; // 128 B
               uint64_t ask_l1_[L1_WORDS]  = {}; // 128 B
               uint64_t bid_l2_             = 0;  //   8 B
               uint64_t ask_l2_             = 0;  //   8 B

    std::unordered_map<uint64_t, Order*> order_map_;

    uint64_t best_bid_ = 0;                      // sentinel: no bids
    uint64_t best_ask_ = MAX_PRICE_LEVELS - 1;   // sentinel: no asks
};
