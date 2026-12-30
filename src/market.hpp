#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bm {

struct Trade {
    int price;  // Integer price ticks.
    int size;   // Shares.
    bool buy;   // Aggressor side.
    bool neutral = false; // Unclassified prints must not become sells.
};

// Optional evidence from a separately reconstructed ITCH execution ledger.
// Prices for the quotes and the signed rounding remainder use $0.0001 units.
struct PrintInfo {
    int offsetNs = 0;
    int subcent = 0;
    std::int64_t bid = 0, ask = 0;
    char type = 0;
    std::uint64_t sequence = 0, match = 0;
};

enum class EventSource { None, Nasdaq, Futu };

struct BookEvent {
    int offsetNs = 0;
    std::uint64_t sequence = 0;
    int bid = 0, ask = 0; // Best prices after the entire (atomic) update.
    int tradeIndex = -1, changeEnd = 0;
    char kind = 0;
    std::int64_t sourceMs = 0; // Optional vendor timestamp in Unix milliseconds.
};

struct DepthChange {
    int price = 0, before = 0, after = 0;
    bool buy = false;
};

// A 100 ms interval. Quantities are the closing book, trades span the interval.
struct Column {
    static constexpr int levels = 128;
    int bid = 0;
    int ask = 0;
    std::array<float, levels> bids{}; // From best bid downwards.
    std::array<float, levels> asks{}; // From best ask upwards.
    std::vector<Trade> trades;
    std::vector<PrintInfo> prints; // Empty or aligned one-to-one with trades.
    EventSource eventSource = EventSource::None;
    static constexpr int durationNs = 100000000;
    int throughNs = durationNs; // Exclusive playback head within this interval.
    int openBid = 0, openAsk = 0;
    std::vector<BookEvent> events;
    std::vector<DepthChange> changes;
    static constexpr int max_events = 32768, max_changes = 262144;
    [[nodiscard]] bool detailed() const noexcept { return eventSource != EventSource::None; }
    [[nodiscard]] Column prefix(std::size_t count, int until) const;
    [[nodiscard]] const Column& atEdge(double fraction, Column& scratch) const {
        if (!detailed() || fraction >= 1) return *this;
        const auto n = before(fraction);
        if (n == events.size()) return *this;
        scratch = prefix(n, std::clamp(static_cast<int>(std::llround(fraction * durationNs)),1,throughNs));
        return scratch;
    }
    [[nodiscard]] std::size_t tradeCount(std::size_t count) const noexcept {
        while (count && events[count-1].tradeIndex < 0) --count;
        return count ? static_cast<std::size_t>(events[count-1].tradeIndex + 1) : 0;
    }
    [[nodiscard]] int changeEnd(std::size_t count) const noexcept {
        return count ? events[count - 1].changeEnd : 0;
    }
    [[nodiscard]] std::size_t eventCount(int offsetNs) const noexcept {
        return std::upper_bound(events.begin(), events.end(), offsetNs,
            [](int t, const BookEvent& e){ return t < e.offsetNs; }) - events.begin();
    }
    [[nodiscard]] std::size_t before(double fraction) const noexcept {
        if (fraction >= 1.) return events.size();
        if (fraction <= 0.) return 0;
        return eventCount(static_cast<int>(std::llround(fraction * durationNs)) - 1);
    }
    [[nodiscard]] const BookEvent* execution(int index) const noexcept {
        for (const auto& e : events) if (e.tradeIndex == index) return &e;
        return nullptr;
    }
    [[nodiscard]] int bidAt(std::size_t count) const noexcept {
        return !detailed() ? bid : count ? events[count - 1].bid : openBid;
    }
    [[nodiscard]] int askAt(std::size_t count) const noexcept {
        return !detailed() ? ask : count ? events[count - 1].ask : openAsk;
    }
    [[nodiscard]] float depthAt(int tick, std::size_t count) const noexcept {
        if (detailed()) {
            for (std::size_t i = changeEnd(count); i < changes.size(); ++i)
                if (changes[i].price == tick) return static_cast<float>(changes[i].before);
        }
        return depth(tick);
    }
    // US Eastern wall clock measured from 1970-01-01 00:00:00, not UTC.
    std::int64_t timestamp_ms = -1;
    // Additional, more distant prices in strictly ascending absolute ticks.
    static constexpr int max_extra = 4096;
    using Sparse = std::vector<std::pair<int, float>>;
    Sparse extra_bids, extra_asks;
    // View anchor for an explicitly empty interval. Never part of the book.
    double gap_center = 0;
    [[nodiscard]] double reference_tick() const noexcept {
        if (has_bid() && has_ask()) return (bid + static_cast<double>(ask)) / 2.;
        if (has_bid()) return bid;
        if (has_ask()) return ask;
        return trades.empty() ? gap_center : trades.back().price;
    }

    [[nodiscard]] bool has_bid() const noexcept { return bids.front() > 0; }
    [[nodiscard]] bool has_ask() const noexcept { return asks.front() > 0; }

    [[nodiscard]] float depth(int price) const noexcept {
        const auto extra = [price](const Sparse& side) {
            const auto it = std::lower_bound(side.begin(), side.end(), price,
                [](const auto& item, int tick) { return item.first < tick; });
            return it != side.end() && it->first == price ? it->second : 0.f;
        };
        if (price <= bid && has_bid()) {
            const auto index = static_cast<unsigned>(bid) - static_cast<unsigned>(price);
            return index < bids.size() ? bids[index] : extra(extra_bids);
        }
        if (price >= ask && has_ask()) {
            const auto index = static_cast<unsigned>(price) - static_cast<unsigned>(ask);
            return index < asks.size() ? asks[index] : extra(extra_asks);
        }
        return 0.0f;
    }
};

class Market {
public:
    using Seq = std::int64_t;
    using PriceVolume = std::array<std::int64_t, 2>; // [0] aggressive sells, [1] buys.
    struct Print {
        Seq frame;
        int offsetNs, index;
        Trade trade;
        int subcent;
        bool detailed;
    };
    struct Quote {
        Seq frame;
        int offsetNs, bid, ask;
    };
    static constexpr int interval_ms = 100;
    // Replay can seek on disk. A live tab has only its in-memory history.
    static constexpr int capacity = 7200;
    static constexpr int liveCapacity = 24 * 60 * 60 * 1000 / interval_ms;
    static constexpr int max_trades = 8192;

    Market() = default;
    explicit Market(int maxColumns) : maxColumns_(maxColumns > 0 ? maxColumns : 1) {}

    // External input is always validated. Rvalues transfer ownership of the
    // trades and both sparse ladders without duplicating their allocations.
    void append(Column column);
    [[nodiscard]] std::int64_t first() const noexcept;
    [[nodiscard]] std::int64_t last() const noexcept { return next_ - 1; }
    [[nodiscard]] double head() const {
        if (history_.empty()) return static_cast<double>(last());
        return static_cast<double>(last()) - (1. - history_.back()->throughNs / double(Column::durationNs));
    }
    // Excludes the recorder queue, allocator overhead and session-wide totals.
    [[nodiscard]] std::size_t historyBytes() const noexcept { return historyBytes_; }
    void trimHistory(std::size_t bytes);
    // Valid for [first(), last()]. References expire when the column is evicted.
    [[nodiscard]] const Column& at(std::int64_t sequence) const;
    // Visit an inclusive range without walking hours of unchanged order books.
    // The first quote is the opening state, even in the middle of a long run.
    template<class Visit>
    void visitQuotes(Seq from, Seq to, Visit visit) const {
        if (from > to) return;
        const auto& c = at(from);
        visit(Quote{from, 0, c.bidAt(0), c.askAt(0)});
        if (!timeline_.empty()) {
            visitIndex(from, to, &Block::quotes, visit);
            return;
        }
        for (Seq i = from; i <= to; ++i) {
            const auto& col = at(i);
            if (i != from) visit(Quote{i, 0, col.bidAt(0), col.askAt(0)});
            for (const auto& e : col.events) visit(Quote{i, e.offsetNs, e.bid, e.ask});
        }
    }
    template<class Visit>
    void visitTrades(Seq from, Seq to, Visit visit) const {
        if (from > to) return;
        if (!timeline_.empty()) {
            visitIndex(from, to, &Block::prints, visit);
            return;
        }
        for (Seq i = from; i <= to; ++i) framePrints(at(i), i, visit);
    }
    [[nodiscard]] std::int64_t timestamp_ms(std::int64_t sequence) const { return at(sequence).timestamp_ms; }
    [[nodiscard]] double center_tick(std::int64_t sequence) const;
    [[nodiscard]] double tick_size() const noexcept { return 0.01; }
    [[nodiscard]] int decimals() const noexcept { return 2; }
    [[nodiscard]] float heat_scale() const noexcept { return heat_scale_; }
    void set_heat_scale(float value);
    // Rolling aggregate over exactly the columns currently retained.
    [[nodiscard]] float volume(int price, bool buy) const noexcept;
    // Full-session aggregate includes preloaded prints and evicted columns.
    [[nodiscard]] std::int64_t session_volume(int price, bool buy) const noexcept;
    [[nodiscard]] std::int64_t session_neutral_volume(int price) const noexcept;
    // Fill contiguous price levels starting at low with session totals up to
    // and including a retained column. The result includes expired history.
    void session_profile_until(std::int64_t sequence, int low, std::span<PriceVolume> result) const;
    void session_neutral_until(std::int64_t sequence, int low, std::span<std::int64_t> result) const;
    static void validate(const Column& column);

private:
    friend class Replay;
    friend class Session;
    // Grow on demand. Immutable snapshots can outlive eviction while a writer drains.
    std::deque<std::shared_ptr<const Column>> history_;
    // Only long live histories maintain this compact chronological index.
    // Blocks are anchored at absolute frame numbers and retire as a unit.
    static constexpr Seq blockSize = 256;
    struct Block {
        std::vector<Print> prints;
        std::vector<Quote> quotes;
        std::size_t bytes() const {
            return sizeof(Block) + prints.capacity() * sizeof(Print) + quotes.capacity() * sizeof(Quote);
        }
    };
    std::deque<Block> timeline_;
    template<class Item, class Visit>
    void visitIndex(Seq from, Seq to, std::vector<Item> Block::*member, Visit visit) const {
        if (from < first() || to > last()) throw std::out_of_range("Unknown column");
        const Seq base = first() / blockSize;
        for (Seq b = from / blockSize; b <= to / blockSize; ++b) {
            const auto& items = timeline_[static_cast<std::size_t>(b - base)].*member;
            for (const auto& item : items) {
                if (item.frame > to) break;
                if (item.frame >= from) visit(item);
            }
        }
    }
    template<class Visit>
    static void framePrints(const Column& c, Seq i, Visit visit) {
        std::size_t event = 0;
        for (int j = 0; j < static_cast<int>(c.trades.size()); ++j) {
            const auto* info = c.prints.empty() ? nullptr : &c.prints[j];
            while (event < c.events.size() && c.events[event].tradeIndex != j) ++event;
            const int ns = event < c.events.size() ? c.events[event].offsetNs :
                           info ? info->offsetNs : Column::durationNs / 2;
            visit(Print{i, ns, j, c.trades[j], info ? info->subcent : 0, c.detailed()});
        }
    }
    std::size_t maxColumns_ = capacity;
    std::size_t historyBytes_ = 0;
    std::int64_t next_ = 0;
    float heat_scale_ = 3200.f;
    std::unordered_map<int, PriceVolume> volume_;
    std::unordered_map<int, PriceVolume> session_volume_;
    std::unordered_map<int, std::int64_t> session_neutral_;
    // For the validated FutuFeed/Replay producer paths only.
    void commit(std::shared_ptr<const Column> column);
    void indexFrame(const Column& column);
    void evictFirst();
    void removeRolling(const Column& column);
    void revise(std::shared_ptr<const Column> column);
    [[nodiscard]] const std::shared_ptr<const Column>& latest_snapshot() const;
};

} // namespace bm
