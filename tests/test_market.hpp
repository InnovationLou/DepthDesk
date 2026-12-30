#pragma once

#include "market.hpp"

#include <random>

namespace bm::test {

// Deterministic full-depth input for functional tests and rendering benchmarks.
// The production market and the application have no synthetic source.
class TestMarket : public Market {
public:
    static constexpr int warmup = 3600;
    static constexpr int start_bid = 14000;
    static constexpr int demo_block = 10;
    static constexpr std::int64_t open_ms = 1767605400000LL; // 2026-01-05 09:30:00 ET wall time.

    TestMarket() {
        for (int i = 0; i < warmup; ++i) advance();
    }
    void advance();

private:
    // Keep the demo queues in ten-share units. Published snapshots and
    // externally supplied feed data always carry individual share counts.
    struct DemoBook {
        int bid = start_bid;
        int ask = start_bid + 1;
        std::array<int, Column::levels> bids{};
        std::array<int, Column::levels> asks{};
    } book_;
    std::mt19937 rng_{0x42C0FFEEu};
    int direction_ = 0;
    int regime_left_ = 0;
    int activity_ = 0;
    int random(int limit);
};

// Give each absolute price a stable background queue, independent of its
// current distance to the inside market. Round prices attract extra orders.
inline int typical_queue(int price) {
    const auto mix = static_cast<std::uint32_t>(price) * 2654435761u;
    const int extra = price % 10 == 0 ? 54 : (price % 4 == 0 ? 18 : 0);
    return 19 + static_cast<int>((mix ^ (mix >> 16)) % 53u) + extra;
}

inline int TestMarket::random(int limit) {
    // Use raw MT output so that replay does not depend on the standard
    // library's choice of uniform_int_distribution implementation.
    return static_cast<int>(rng_() % static_cast<unsigned>(limit));
}

inline void TestMarket::advance() {
    Column snapshot;

    // Orders rest at absolute prices. Wall placement and cancellation are
    // independent of the viewport, with a shorter lifetime near the touch.
    auto update_side = [&](auto& side, int best, int sign) {
        for (int i = 0; i < Column::levels; ++i) {
            auto& quantity = side[i];
            const int roll = random(10000);
            const int price = best + sign * i;
            const int typical = typical_queue(price);
            if (quantity >= 160) {
                if (roll < (i < 3 ? 550 : 24)) quantity = typical;
                else if (roll < 400) quantity = std::clamp(quantity + random(13) - 6, 160, 360);
            } else if (i >= 3 && roll < (quantity == 0 ? 720 : 2)) {
                quantity = 171 + random(176);
            } else if (quantity == 0) {
                quantity = typical;
            } else if (i == 0) {
                if (roll < 1350) {
                    const int change = random(11) - 5 - (quantity > 32 ? 6 : 0);
                    quantity = std::max(1, quantity + change);
                }
            } else if (roll < (i < 6 ? 1650 : 350)) {
                const int target = i < 3 ? typical / 2 : typical;
                const int change = (target - quantity) / 5 + random(19) - 9;
                quantity = std::clamp(quantity + change, 3, 150);
            }
        }
    };
    update_side(book_.bids, book_.bid, -1);
    update_side(book_.asks, book_.ask, 1);

    // Bursts of directional market orders consume actual resting quantities.
    if (regime_left_ == 0) {
        regime_left_ = 26 + random(115);
        direction_ = random(51) - 25;
        activity_ = 13 + random(28);
        if (random(6) == 0) activity_ += 19;
    }
    --regime_left_;
    if (random(100) < activity_) {
        const int bias = std::clamp(50 + direction_ - (book_.bid - start_bid) / 2, 0, 100);
        const bool buy = random(100) < bias;
        const int sign = buy ? 1 : -1;
        auto& resting = buy ? book_.asks : book_.bids;
        auto& following = buy ? book_.bids : book_.asks;
        int remaining = (random(100) < 5) ? 36 + random(115) : 1 + random(12);
        while (remaining > 0) {
            const int fill = std::min(remaining, resting.front());
            snapshot.trades.push_back({buy ? book_.ask : book_.bid, fill * demo_block, buy});
            remaining -= fill;
            resting.front() -= fill;
            if (resting.front() != 0) break;

            // A depleted level moves the touch and a new limit order joins
            // the opposite side. Shift the ladders without moving old orders.
            book_.bid += sign;
            book_.ask += sign;
            std::move(resting.begin() + 1, resting.end(), resting.begin());
            const int far = (buy ? book_.ask : book_.bid) + sign * (Column::levels - 1);
            resting.back() = typical_queue(far);
            std::move_backward(following.begin(), following.end() - 1, following.end());
            following.front() = 13 + random(32);
        }
    }
    snapshot.bid = book_.bid;
    snapshot.ask = book_.ask;
    for (int i = 0; i < Column::levels; ++i) {
        snapshot.bids[i] = static_cast<float>(book_.bids[i] * demo_block);
        snapshot.asks[i] = static_cast<float>(book_.asks[i] * demo_block);
    }
    snapshot.timestamp_ms = open_ms + (last() + 1) * interval_ms;
    append(std::move(snapshot));
}

} // namespace bm::test
