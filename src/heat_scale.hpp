#pragma once

#include "chart.hpp"
#include "market.hpp"
#include <cmath>

namespace bm {

// Use resting sizes in the price/time window actually being drawn. Sampling
// at fixed absolute frame numbers keeps the colours steady as time scrolls.
class HeatScale {
    using Seq = std::int64_t;
    Seq first_ = -1, last_ = -1;
    std::size_t lastEvent_ = 0;
    int low_ = 0, high_ = 0;
    std::vector<float> sizes_;

    void sample(const Column& c) {
        const auto dense = [&](const auto& side, int best, int sign) {
            if (!best) return;
            const int first = sign > 0 ? low_ - best : best - high_;
            const int last = sign > 0 ? high_ - best : best - low_;
            for (int j = std::max(0, first); j <= std::min(Column::levels - 1, last); ++j)
                if (side[j] > 0) sizes_.push_back(side[j]);
        };
        dense(c.bids, c.bid, -1);
        dense(c.asks, c.ask, 1);
        for (const auto* side : {&c.extra_bids, &c.extra_asks}) {
            auto it = std::lower_bound(side->begin(), side->end(), low_,
                [](const auto& level, int p) { return level.first < p; });
            for (; it != side->end() && it->first <= high_; ++it) sizes_.push_back(it->second);
        }
    }
public:
    void invalidate() { last_ = -1; }
    void adjust(Market& m, const View& v, double width, double height) {
        if (!v.showHeat || width <= 0 || height <= 0 || m.last() < m.first()) return;
        const Seq first = std::max(m.first(), static_cast<Seq>(std::floor(v.right + 1 - width / v.step)));
        const Seq last = std::min(m.last(), static_cast<Seq>(std::ceil(v.right)));
        const int low = static_cast<int>(std::floor(v.center - height * .5 / v.row));
        const int high = static_cast<int>(std::ceil(v.center + height * .5 / v.row));
        if (first > last) return;
        const auto cutoff = m.at(last).before(v.right+1-last);
        if (first == first_ && last == last_ && low == low_ && high == high_ && cutoff == lastEvent_) return;
        lastEvent_ = cutoff;
        first_ = first;
        last_ = last;
        low_ = low;
        high_ = high;
        sizes_.clear();
        const Seq stride = (last - first + 64) / 64;
        Column scratch;
        const auto& book = m.at(last).atEdge(v.right+1-last, scratch);
        for (Seq i = first + (stride - first % stride) % stride; i <= last; i += stride)
            sample(i == last ? book : m.at(i));
        if (sizes_.empty()) sample(book);
        if (sizes_.empty()) return;
        // The top 0.2% may saturate. Do not let an isolated outlier suppress
        // normal liquidity, or a uniform small book turn completely red.
        const auto n = sizes_.size();
        auto upper = sizes_.end() - 1 - n / 500;
        std::nth_element(sizes_.begin(), upper, sizes_.end());
        const float tail = *upper;
        auto middle = sizes_.begin() + (n - 1) / 2;
        std::nth_element(sizes_.begin(), middle, sizes_.end());
        const float peak = std::max(tail, 2 * *middle);
        const float unit = std::max(1.f, std::pow(10.f, std::floor(std::log10(peak))) / 5);
        m.set_heat_scale(std::min(16777216.f, std::ceil(peak / unit) * unit));
    }
};
} // namespace bm
