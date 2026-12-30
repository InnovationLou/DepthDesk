#pragma once

#include "futu.hpp"

#include <atomic>
#include <deque>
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
    void push() {
        Column c;
        c.timestamp_ms = 1767605400000LL + next++ * Market::interval_ms;
        c.bid = price;
        c.ask = price + 1;
        c.bids.front() = c.asks.front() = 100;
        c.trades.push_back({price, 10, true});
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
    impl_->next = 0;
    impl_->queue.clear();
    impl_->push();
}
void FutuFeed::stop() {
    if (!impl_->running) return;
    impl_->running = false;
    ++stops;
    impl_->push(); // The last (partial) interval becomes available only at stop.
}
bool FutuFeed::pop(Column& out) {
    if (impl_->queue.empty()) return false;
    out = std::move(impl_->queue.front());
    impl_->queue.pop_front();
    return true;
}
FutuStatus FutuFeed::status() const {
    if (!impl_->running) return {};
    impl_->push();
    return {FutuState::Live, "test"};
}
} // namespace bm
