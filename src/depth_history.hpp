#pragma once

#include "market.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace bm {

struct DepthHistory {
    struct Change {
        Market::Seq frame;
        int offsetNs;
        int before, after;
        std::int64_t ageNs;
    };
    static constexpr std::int64_t windowNs = 60'000'000'000;
    int current = 0;
    bool buy = false;
    std::int64_t spanNs = 0;
    std::vector<Change> changes; // Newest first, including ties in reverse event order.
};

// Stay at the absolute price even as the best quotes move. A trade alone is
// not evidence of a queue change. Only book updates can change this trace.
inline DepthHistory depthHistory(const Market& market, Market::Seq frame, int offsetNs, int tick) {
    DepthHistory result;
    const auto& head = market.at(frame);
    if (tick <= 0) return result;
    offsetNs = head.detailed() ? std::clamp(offsetNs, 0, head.throughNs - 1) : 0;
    const auto count = head.eventCount(offsetNs);
    if (!head.bidAt(count) && !head.askAt(count)) return result;
    result.current = static_cast<int>(head.depthAt(tick, count));
    result.buy = tick <= head.bidAt(count);

    // Limit work on unusually dense feeds. The UI uses the actual covered
    // span, including when a gap, a seek or this limit shortens the trace.
    constexpr std::size_t maxPoints = 1024;
    std::size_t work = 0;
    int quantity = result.current;
    for (auto i = frame; ; --i) {
        const auto& c = market.at(i);
        const auto age = (frame - i) * Column::durationNs + offsetNs;
        if (c.detailed()) {
            for (auto n = i == frame ? count : c.events.size(); n; --n) {
                const auto& event = c.events[n-1];
                const auto elapsed = age - event.offsetNs;
                result.spanNs = std::min(elapsed, DepthHistory::windowNs);
                // The first snapshot establishes a baseline, not an increase
                // from zero. Never infer a change across a missing book.
                if (elapsed >= DepthHistory::windowNs || (!c.bidAt(n-1) && !c.askAt(n-1)))
                    return result;
                const int begin = c.changeEnd(n-1);
                work += 1 + event.changeEnd - begin;
                if (work > 1'000'000) return result;
                // Both legs of a bid-to-ask switch belong to one atomic push.
                std::int64_t prior = quantity;
                for (int j = begin; j < event.changeEnd; ++j) {
                    const auto& d = c.changes[j];
                    if (d.price == tick) prior += d.before - d.after;
                }
                if (prior == quantity) continue;
                result.changes.push_back({i, event.offsetNs, static_cast<int>(prior), quantity, elapsed});
                if (result.changes.size() == maxPoints) return result;
                quantity = static_cast<int>(prior);
            }
        }
        result.spanNs = std::min(age, DepthHistory::windowNs);
        if (age >= DepthHistory::windowNs || i == market.first()) break;
        const auto& previous = market.at(i-1);
        if (c.timestamp_ms - previous.timestamp_ms != Market::interval_ms ||
            previous.eventSource != c.eventSource || (!previous.bid && !previous.ask)) break;
        const int prior = static_cast<int>(previous.depth(tick));
        if (prior == quantity) continue;
        if (c.detailed()) break; // No event accounts for the discontinuity.
        result.changes.push_back({i, 0, prior, quantity, age});
        quantity = prior;
    }
    return result;
}

} // namespace bm
