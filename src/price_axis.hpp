#pragma once

#include "chart.hpp"
#include "market.hpp"
#include <cmath>

namespace bm {

// Runs once per *visible* time window, not on every quote in every tab.
// History is immutable. A new file or a seek invalidates the cached interval.
class PriceAxis {
    using Seq = std::int64_t;
    Seq first_ = -1, last_ = -1;
    std::size_t leftEvent_ = 0, rightEvent_ = 0;
    double height_ = 0, width_ = 0, step_ = 0;
    AxisMode mode_ = AxisMode::Manual;

    struct Range {
        int low = 0, high = 0;
        void include(int tick) {
            if (tick <= 0) return;
            if (!low || tick < low) low = tick;
            high = std::max(high, tick);
        }
        void quote(const Column& c) {
            if (c.has_bid()) include(c.bid);
            if (c.has_ask()) include(c.ask);
        }
        double mid() const { return (low + double(high)) * .5; }
    };

    static Range prices(const Market& market, Seq first, Seq last, AxisMode mode,
                        std::size_t left, std::size_t right) {
        Range range;
        if (mode != AxisMode::Bbo) {
            // On long live views only the two boundary frames can be partial.
            const bool indexed = last - first >= Market::capacity && mode != AxisMode::Last;
            if (indexed) {
                if (mode == AxisMode::Fit)
                    market.visitQuotes(first + 1, last - 1, [&](const Market::Quote& q) {
                        range.include(q.bid);
                        range.include(q.ask);
                    });
                market.visitTrades(first + 1, last - 1, [&](const Market::Print& p) {
                    range.include(p.trade.price);
                });
            }
            for (Seq i = last; i >= first; i = indexed && i == last ? first : i - 1) {
                const auto& c = market.at(i);
                if (c.detailed()) {
                    const auto begin = i == first ? left : 0;
                    const auto end = i == last ? right : c.events.size();
                    if (mode == AxisMode::Fit) {
                        range.include(c.bidAt(begin));
                        range.include(c.askAt(begin));
                    }
                    for (auto j = end; j > begin; --j) {
                        const auto& e = c.events[j-1];
                        if (mode == AxisMode::Fit) { range.include(e.bid); range.include(e.ask); }
                        if (e.tradeIndex >= 0) {
                            range.include(c.trades[e.tradeIndex].price);
                            if (mode == AxisMode::Last) return range;
                        }
                    }
                    continue;
                }
                if (mode == AxisMode::Last && !c.trades.empty()) {
                    range.include(c.trades.back().price);
                    return range;
                }
                if (mode == AxisMode::Fit) range.quote(c);
                for (const auto& trade : c.trades) range.include(trade.price);
            }
        }
        if (!range.low) {
            range.include(market.at(last).bidAt(right));
            range.include(market.at(last).askAt(right));
        }
        if (!range.low) range.include(static_cast<int>(std::round(market.center_tick(last))));
        return range;
    }

public:
    static constexpr double minRow = .1, maxRow = 48., defaultRow = 10.5;

    void invalidate() { last_ = -1; }

    void adjust(const Market& market, View& v, double width, double height, bool following,
                bool keepAnchor = false) {
        if (height < 24 || width <= 0 || market.last() < market.first()) return;
        const Seq last = std::min(market.last(), static_cast<Seq>(std::ceil(v.right)));
        const Seq first = std::max(market.first(), static_cast<Seq>(std::floor(v.right + 1 - width / v.step)));
        if (first > last) return;
        const bool sameScale = height == height_ && width == width_ &&
                               step_ == v.step && mode_ == v.axisMode;
        const auto left = market.at(first).before(v.right + 1 - width / v.step - first);
        const auto right = market.at(last).before(v.right + 1 - last);
        if (sameScale && first == first_ && last == last_ && left == leftEvent_ && right == rightEvent_) return;
        leftEvent_ = left;
        rightEvent_ = right;
        const auto advanced = last - last_;
        const bool streaming = sameScale && following && last_ >= 0 && advanced >= 0 && advanced <= 20;
        first_ = first;
        last_ = last;
        height_ = height;
        width_ = width;
        step_ = v.step;
        mode_ = v.axisMode;
        if (keepAnchor || v.axisMode == AxisMode::Manual) return;
        const auto range = prices(market, first, last, v.axisMode, left, right);
        if (!range.low) return;
        const double span = height / v.row;
        const double extent = range.high - range.low;
        if (v.axisMode == AxisMode::Bbo || v.axisMode == AxisMode::Last) {
            // Manual magnification still follows the market. Allow the user
            // to zoom around an off-centre pointer until new data arrives.
            const double room = std::max(0., span * .32 - extent * .5);
            v.center = std::clamp(v.center, range.mid() - room, range.mid() + room);
            return;
        }
        const double required = (extent + 2.) / .74;
        const double target = std::clamp(required, height / defaultRow, height / minRow);
        double next = target;
        if (streaming) {
            // Let new extremes in immediately, but don't pump the scale as
            // old extremes roll out. Small fluctuations use the spare margin.
            if (target < span * .90)
                next = target + (span - target) * std::exp(-double(advanced) / 12.);
            else if (target <= span * 1.06)
                next = span;
        }
        v.row = std::clamp(height / next, minRow, defaultRow);
        if (extent > next) {
            // Beyond even the widest scale, keep the current market visible.
            v.center = market.center_tick(last);
        } else if (!streaming) {
            v.center = range.mid();
        } else {
            const double room = std::max(0., next * .41 - extent * .5);
            v.center = std::clamp(v.center, range.mid() - room, range.mid() + room);
        }
    }
};
} // namespace bm
