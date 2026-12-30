#pragma once

#include "futu.hpp"

#include <atomic>
#include <deque>
#include <optional>
#include <stdexcept>
#include <utility>

// Include in exactly one translation unit per test executable in place of futu.cpp.
namespace {
std::atomic<int> starts = 0;
std::atomic<int> stops = 0;
}

// The test target links this deterministic in-process stream in place of
// OpenD. No local service, credentials or user preferences are consulted.
namespace bm {
struct FutuFeed::Impl {
    std::deque<Column> queue;
    int price = 0;
    int next = 0;
    bool running = false;
    bool previews = false;
    bool depth = false;
    std::optional<Column> quiet;
    void push() {
        Column c;
        const auto frame = previews ? next / 3 : next;
        c.timestamp_ms = 1767605400000LL + frame * Market::interval_ms;
        c.bid = price;
        c.ask = price + 1;
        c.bids.front() = c.asks.front() = 100;
        if (previews) {
            c.eventSource = EventSource::Futu;
            c.openBid = c.bid;
            c.openAsk = c.ask;
            if (depth) {
                c.bids.front() = static_cast<float>(101 + frame);
                c.changes.push_back({price, 100 + frame, 101 + frame, true});
                c.events.push_back({0, 0, c.bid, c.ask, -1, 1, 'L'});
            }
            for (int i = 0; i <= next % 3; ++i) {
                c.trades.push_back({price, 10, i == 0, i == 1});
                c.events.push_back({(i + 1) * 1000000, static_cast<std::uint64_t>(frame * 3 + i + 1),
                                    c.bid, c.ask, i, int(depth), 'T'});
            }
            if (next % 3 != 2) c.throughNs = c.events.back().offsetNs + 1;
            if (!queue.empty() && queue.back().timestamp_ms == c.timestamp_ms) queue.pop_back();
        } else c.trades.push_back({price, 10, true});
        ++next;
        queue.push_back(std::move(c));
    }
};
FutuFeed::FutuFeed() : impl_(std::make_unique<Impl>()) {}
FutuFeed::~FutuFeed() { stop(); }
void FutuFeed::start(std::string symbol, unsigned short port) {
    if (!symbol.starts_with("US.") || !port) throw std::runtime_error("Bad test subscription");
    stop();
    ++starts;
    impl_->running = true;
    impl_->price = symbol == "US.AAPL" ? 19000 : 14000;
    impl_->depth = symbol.starts_with("US.BATCH");
    impl_->previews = impl_->depth || symbol == "US.PREVIEW" || symbol == "US.QUIET";
    impl_->quiet.reset();
    impl_->next = 0;
    impl_->queue.clear();
    impl_->push();
    if (symbol == "US.QUIET") impl_->quiet = impl_->queue.back();
}
void FutuFeed::stop() {
    if (!impl_->running) return;
    impl_->running = false;
    ++stops;
    if (impl_->previews) {
        if (impl_->quiet && impl_->queue.empty()) impl_->queue.push_back(*impl_->quiet);
        if (!impl_->queue.empty()) impl_->queue.back().throughNs = Column::durationNs;
    } else impl_->push(); // The last (partial) interval becomes available only at stop.
}
bool FutuFeed::pop(Column& out, bool includePreview) {
    if (impl_->queue.empty()) return false;
    if (!includePreview && impl_->queue.front().throughNs < Column::durationNs) return false;
    out = std::move(impl_->queue.front());
    impl_->queue.pop_front();
    return true;
}
FutuStatus FutuFeed::status() const {
    if (!impl_->running) return {};
    if (!impl_->quiet) impl_->push();
    return {FutuState::Live, "test"};
}
} // namespace bm
