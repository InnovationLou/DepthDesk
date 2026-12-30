#pragma once

#include "market.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace bm::bubbles {

using Seq = std::int64_t;

struct Bubble {
    int price = 0;
    Seq first = 0, last = 0, buys = 0, sells = 0;
    int buyCount = 0, sellCount = 0;
    Seq neutral = 0;
    int neutralCount = 0;
    double center = 0;  // Absolute time in 100 ms bins, measured from the left edge.
    float radius = 0;   // DIPs.
    int tradeIndex = -1; // Only individual prints have a single source record.
    int subcent = 0;
    [[nodiscard]] double tick() const { return price + subcent / 100.; }

    [[nodiscard]] Seq total() const { return buys + sells + neutral; }
    void add(Seq index, const Trade& trade, double offset = .5) {
        if (!total()) first = index;
        last = index;
        if (trade.neutral) {
            neutral += trade.size;
            ++neutralCount;
        } else {
            (trade.buy ? buys : sells) += trade.size;
            ++(trade.buy ? buyCount : sellCount);
        }
        const double t = static_cast<double>(index) + offset;
        center += (t - center) * trade.size / static_cast<double>(total());
    }
};

class Layout {
    struct Pending {
        Bubble group;
        std::size_t output = 0;
    };
    std::unordered_map<int, Pending> latest_;
    double step_ = 1, row_ = 1;
    int selected_ = 0;
    float limit_ = 1, minimum_ = 1;

    // Radius is in screen units, even when several ticks share a pixel.
    // Small odd lots remain visible without overpowering a larger execution.
    [[nodiscard]] float radius(Seq shares) const {
        const float n = static_cast<float>(shares);
        return std::sqrt(minimum_ * minimum_ +
                         (limit_ * limit_ - minimum_ * minimum_) * n / (n + 175.f));
    }

public:
    std::vector<Bubble> dots;
    std::vector<std::size_t> hits;

    void build(const Market& m, Seq first, Seq last, double step, double row, float scale,
               bool individual = false, double leftTime = -1, double endTime = 1.e18) {
        dots.clear();
        hits.clear();
        latest_.clear();
        step_ = step;
        row_ = row;
        minimum_ = 2.15f * scale;
        limit_ = scale * static_cast<float>(std::clamp(row * .72 + 1., 7.5, 15.));

        // At wide time scales a fixed block would split a single bubble many
        // times per pixel. Keep boundaries aligned to absolute frame numbers.
        const double maxSpan = std::clamp(1.7 * limit_, 6., 22.);
        Seq block = 256;
        if (!individual && step < .06)
            while (block < Market::liveCapacity && block * step < maxSpan) block *= 2;
        Seq blockStart = first / block * block;
        // Replay the left margin for grouping decisions only.
        const Seq begin = individual ? first : std::max(m.first(), blockStart);
        m.visitTrades(begin, last, [&](const Market::Print& p) {
            const auto i = p.frame;
            const auto& t = p.trade;
            const double offset = p.offsetNs / double(Column::durationNs);
            const double time = static_cast<double>(i) + offset;
            if (p.detailed && i >= first && (time < leftTime || time >= endTime)) return;
            if (individual) {
                auto& dot = dots.emplace_back(Bubble{t.price});
                dot.add(i, t, offset);
                dot.tradeIndex = p.index;
                dot.subcent = p.subcent;
                return;
            }
            // An entire block may pass without a trade, or many prints may
            // share its first frame. Reset once on the first print we see.
            if (i - blockStart >= block) {
                latest_.clear();
                blockStart = i / block * block;
            }
            auto& pending = latest_[t.price];
            auto& group = pending.group;
            const bool collides = (time - group.center) * step <=
                                  radius(group.total()) + radius(t.size) + 1.;
            if (!group.total() || ((i != group.last || p.detailed) &&
                (!collides || static_cast<double>(i - group.first) * step > maxSpan))) {
                group = Bubble{t.price};
                pending.output = 0;
            }
            group.add(i, t, offset);
            if (i < first) return;
            if (!pending.output) {
                dots.push_back(Bubble{t.price});
                pending.output = dots.size();
            }
            dots[pending.output - 1].add(i, t, offset);
        });
        for (auto& dot : dots) dot.radius = radius(dot.total());
        // Large first, small last. A small trade can never hide behind a large one.
        std::sort(dots.begin(), dots.end(), [](const Bubble& a, const Bubble& b) {
            if (a.total() != b.total()) return a.total() > b.total();
            if (a.first != b.first) return a.first < b.first;
            if (a.price != b.price) return a.price < b.price;
            return a.tradeIndex > b.tradeIndex;
        });
    }

    void hit(double mouseIndex, double mousePrice, int cycle) {
        hits.clear();
        const auto distance2 = [&](std::size_t i) {
            const auto& dot = dots[i];
            const double dx = (mouseIndex - dot.center) * step_;
            const double dy = (mousePrice - dot.tick()) * row_;
            return dx * dx + dy * dy;
        };
        for (std::size_t i = 0; i < dots.size(); ++i) {
            const double r = dots[i].radius + 1;
            if (distance2(i) <= r * r) hits.push_back(i);
        }
        if (hits.empty()) return;
        std::sort(hits.begin(), hits.end(), [&](std::size_t a, std::size_t b) {
            const double da = distance2(a), db = distance2(b);
            return da != db ? da < db : a > b;
        });
        const int n = static_cast<int>(hits.size());
        selected_ = (cycle % n + n) % n;
    }

    [[nodiscard]] int selection() const { return selected_; }
    [[nodiscard]] const Bubble* selected() const {
        return hits.empty() ? nullptr : &dots[hits[selected_]];
    }
};

} // namespace bm::bubbles
