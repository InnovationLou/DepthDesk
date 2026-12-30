#include "test_market.hpp"
#include "market.hpp"
#include "depth_history.hpp"

#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>

namespace {
using bm::Column;
using bm::Market;

void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

template<class Error, class Action>
void must_throw(Action action) {
    try {
        action();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error("Expected an exception");
}

Column example() {
    Column column;
    column.bid = 100;
    column.ask = 103;
    column.bids.front() = 15;
    column.asks.front() = 18;
    column.bids.back() = 25;
    column.asks.back() = 28;
    column.trades = {{102, 6, true}, {102, 8, true}, {102, 9, false}, {99, 4, false}};
    return column;
}

void check_depth() {
    const auto c = example();
    require(c.depth(100) == 15 && c.depth(103) == 18, "Inside market");
    require(c.depth(101) == 0 && c.depth(102) == 0, "Spread must be empty");
    require(c.depth(101 - Column::levels) == 25 && c.depth(102 + Column::levels) == 28,
            "Last visible level");
    require(c.depth(100 - Column::levels) == 0 && c.depth(103 + Column::levels) == 0,
            "Outside the ladder");
    require(c.depth(std::numeric_limits<int>::min()) == 0 &&
            c.depth(std::numeric_limits<int>::max()) == 0, "Distant prices");
}

void check_depth_history() {
    Market market;
    auto c = example();
    market.append(c);
    c.bid = 101;
    c.bids[0] = 200;
    c.bids[1] = 15;
    market.append(c);
    c.bids[1] = 8;
    market.append(c);
    c.bids[1] = 0;
    market.append(c);
    const auto earlier = bm::depthHistory(market, 2, 90000000, 100);
    require(earlier.buy && earlier.current == 8 && earlier.changes.size() == 1 &&
            earlier.changes.front().before == 15 && earlier.changes.front().frame == 2,
            "Snapshot history followed the best quote instead of the price, or looked ahead");
    const auto empty = bm::depthHistory(market, 3, 0, 100);
    require(!empty.current && empty.changes.size() == 2 && empty.changes[0].before == 8 &&
            !empty.changes[0].after && empty.changes[1].ageNs == Column::durationNs,
            "Disappearing level lost its history");

    Column gap;
    gap.gap_center = 101;
    market.append(gap);
    c.bids[1] = 60;
    market.append(c);
    require(bm::depthHistory(market, 4, 0, 100).changes.empty() &&
            bm::depthHistory(market, 5, 0, 100).changes.empty(), "Empty frame fabricated a change");
    c.bids[1] = 10;
    c.timestamp_ms = 800;
    market.append(c);
    require(bm::depthHistory(market, 6, 0, 100).changes.empty(), "History crossed a timestamp gap");
    market.trimHistory(0);
    require(bm::depthHistory(market, market.first(), 0, 100).changes.empty(), "Evicted frame in history");

    Market live(Market::liveCapacity);
    c = example();
    for (int i = 0; i <= 602; ++i) {
        c.bids[0] = i < 2 ? 100.f : i == 2 ? 200.f : 300.f;
        live.append(c);
    }
    const auto recent = bm::depthHistory(live, live.last(), 0, 100);
    require(recent.spanNs == 60'000'000'000 && recent.changes.size() == 1 &&
            recent.changes.front().frame == 3 && recent.changes.front().before == 200,
            "Snapshot window must include changes strictly after its starting state");
}

void check_depth_event_order() {
    Column c;
    c.eventSource = bm::EventSource::Futu;
    c.openBid = 100;
    c.openAsk = 101;
    c.bid = 99;
    c.ask = 100;
    c.bids[0] = 10;
    c.asks[0] = 6;
    c.events = {{10, 0, 99, 100, -1, 2, 'L'}, {10, 0, 99, 100, -1, 3, 'L'}};
    c.changes = {{100, 20, 0, true}, {100, 0, 15, false}, {100, 15, 6, false}};
    Market market;
    market.append(c);
    auto result = bm::depthHistory(market, 0, 9, 100);
    require(result.current == 20 && result.buy && result.changes.empty(), "Future side leaked");
    result = bm::depthHistory(market, 0, 10, 100);
    require(!result.buy && result.current == 6 && result.changes.size() == 2 &&
            result.changes[0].before == 15 && result.changes[0].after == 6 &&
            result.changes[1].before == 20 && result.changes[1].after == 15,
            "Atomic side switch or equal-time updates produced a false intermediate size");
    c.openBid = c.openAsk = 0;
    c.events = {{10, 0, 99, 100, -1, 2, 'L'}};
    c.changes = {{99, 0, 10, true}, {100, 0, 6, false}};
    Market initial;
    initial.append(c);
    const auto first = bm::depthHistory(initial, 0, 12, 100);
    require(first.current == 6 && first.changes.empty() && first.spanNs == 2,
            "Initial book should not be labeled as a new order");
}

void check_feed() {
    Market market;
    require(market.first() == 0 && market.last() == -1, "Feed starts empty");
    must_throw<std::out_of_range>([&] { (void)market.at(0); });
    market.append(example());
    require(market.volume(102, true) == 14 && market.volume(102, false) == 9 &&
            market.volume(99, false) == 4 && market.volume(99, true) == 0, "Aggressor totals");
    require(market.session_volume(102, true) == 14 && market.session_volume(99, true) == 0 &&
            market.at(0).depth(100) == 15, "Feed quantities must remain unscaled");
    auto reject = [&](auto change) {
        auto bad = example();
        change(bad);
        must_throw<std::invalid_argument>([&] { market.append(bad); });
        require(market.last() == 0 && market.volume(102, true) == 14, "Failed append mutated state");
    };
    reject([](Column& c) { c.ask = c.bid; });
    reject([](Column& c) { c.bids[0] = 0; });
    reject([](Column& c) { c.asks[22] = -1; });
    reject([](Column& c) { c.bids.back() = std::numeric_limits<float>::infinity(); });
    reject([](Column& c) { c.asks.front() = std::numeric_limits<float>::quiet_NaN(); });
    reject([](Column& c) { c.trades[0].size = 0; });
    reject([](Column& c) { c.trades.resize(Market::max_trades + 1, {100, 5, true}); });

    auto empty = example();
    empty.trades.clear();
    for (int i = 1; i < Market::capacity; ++i) market.append(empty);
    require(market.first() == 0 && market.volume(102, true) == 14, "Full ring capacity");
    must_throw<std::invalid_argument>([&] { market.append(market.at(0)); });
    auto repeated = market.at(0);
    repeated.timestamp_ms = -1;
    market.append(repeated);
    require(market.first() == 1 && market.volume(102, false) == 9, "Repeated snapshot at wrap");
    for (int i = 0; i < Market::capacity; ++i) market.append(empty);
    require(market.first() == Market::capacity + 1 && market.volume(102, true) == 0 &&
            market.volume(99, false) == 0, "Expired trade volume");
    require(market.session_volume(102, true) == 28 && market.session_volume(102, false) == 18 &&
            market.session_volume(99, false) == 8, "Session volume must survive rollover");
    auto big = example();
    big.trades = {{105, 1500000000, true}, {105, 1500000000, true}};
    market.append(big);
    require(market.session_volume(105, true) == 3000000000LL &&
            market.session_volume(105, false) == 0, "Session counter must be 64-bit");
}

void check_historical_profile() {
    Market market;
    auto column = example();
    column.trades = {{100, 1500000000, true}, {100, 1500000000, true}, {100, 50, false}};
    market.append(column);
    column.trades.clear();
    for (int i = 1; i < Market::capacity - 1; ++i) market.append(column);
    column.trades = {{100, 12, true}, {102, 3, false}, {102, 8, false}};
    market.append(column);

    const auto right = market.last();
    std::array<Market::PriceVolume, 3> profile{};
    market.session_profile_until(right, 100, profile);
    const auto frozen = profile;
    require(frozen[0] == Market::PriceVolume{50, 3000000012LL} &&
            frozen[1] == Market::PriceVolume{} && frozen[2] == Market::PriceVolume{11, 0},
            "Rightmost trades and both price endpoints must be included");

    // New prints also evict the first column. The old 3 billion shares must
    // remain in the profile, and no newer buy or sell may leak into history.
    column.trades = {{99, 30, true}, {100, 20, false}, {101, 4, true}, {103, 30, false}};
    market.append(column);
    column.trades = {{100, 9, true}, {102, 40, false}, {102, 6, true}};
    market.append(column);
    market.session_profile_until(market.last(), 100, profile);
    require(profile[0] == Market::PriceVolume{70, 3000000021LL} &&
            profile[1] == Market::PriceVolume{0, 4} && profile[2] == Market::PriceVolume{51, 6},
            "Current profile after new prints");
    market.session_profile_until(right, 100, profile);
    require(profile == frozen, "New prints changed the historical profile");
    market.session_profile_until(market.first(), 100, profile);
    require(profile[0] == Market::PriceVolume{50, 3000000000LL} &&
            profile[1] == Market::PriceVolume{} && profile[2] == Market::PriceVolume{},
            "Oldest retained column must still include the expired prefix");
    must_throw<std::out_of_range>([&] { market.session_profile_until(market.first() - 1, 100, profile); });
    must_throw<std::out_of_range>([&] { market.session_profile_until(market.last() + 1, 100, profile); });
    must_throw<std::out_of_range>([&] {
        market.session_profile_until(right, std::numeric_limits<int>::max(), profile);
    });
}

void check_history_budget() {
    Market market(4);
    auto c = example();
    c.trades.push_back({102, 3, false, true});
    for (int i = 0; i < 4; ++i) market.append(c);
    const auto bytes = market.historyBytes();
    require(bytes > 4 * sizeof(Column), "Missing trade memory in history budget");
    market.trimHistory(bytes / 2);
    require(market.first() == 2 && market.last() == 3 && market.historyBytes() == bytes / 2 &&
            market.at(2).timestamp_ms == 200 && market.volume(102, true) == 28,
            "Budget eviction changed time or rolling totals");
    market.append(c);
    std::array<Market::PriceVolume, 1> profile{};
    std::array<std::int64_t, 1> neutral{};
    market.session_profile_until(2, 102, profile);
    market.session_neutral_until(2, 102, neutral);
    require(profile[0] == Market::PriceVolume{27, 42} && neutral[0] == 9,
            "Expired trades missing from historical profile");
    market.trimHistory(0);
    require(market.first() == 4 && market.last() == 4 && market.historyBytes() == bytes / 4 &&
            market.volume(102, true) == 14 && market.session_volume(102, true) == 70,
            "Trimming must retain the current book and session profile");
    for (int i = 0; i < 5; ++i) market.append(c);
    require(market.first() == 6 && market.last() == 9 && market.historyBytes() == bytes &&
            market.volume(102, true) == 56, "Column cap after budget eviction");
}

void check_live_index() {
    // Force both whole-block and partial-block eviction with a small live cache.
    Market market(Market::capacity + 1);
    Column c;
    c.eventSource = bm::EventSource::Futu;
    c.bid = 100;
    c.bids[0] = 100;
    for (int i = 0; i < 8200; ++i) {
        c.openBid = c.bid;
        if (i % 5 == 0) c.bid = 201 - c.bid;
        c.trades = {{100, 7, true}, {100, 3, false, true}};
        c.events = {{0, 0, c.openBid, 0, 0, 0, 'T'},
                    {100, 0, c.bid, 0, -1, 0, 'L'},
                    {125, 0, c.bid, 0, 1, 0, 'T'}};
        market.append(c);
    }
    const auto checkRange = [&] {
        const auto first = market.first(), last = market.last();
        int bid = 0;
        market.visitQuotes(first, last, [&](const Market::Quote& q) {
            require(q.frame >= first && q.frame <= last, "Expired quote in live index");
            const auto& frame = market.at(q.frame);
            require(q.bid == (q.offsetNs ? frame.bid : frame.openBid) &&
                    (q.frame == first || (q.offsetNs == 100 && bid != q.bid)),
                    "Indexed quote out of order");
            bid = q.bid;
        });
        require(bid == market.at(last).bid, "Latest indexed quote lost");
        int prints = 0;
        market.visitTrades(first, last, [&](const Market::Print& p) {
            require(p.frame == first + prints / 2 && p.index == prints % 2 && p.detailed &&
                    p.offsetNs == (p.index ? 125 : 0) && p.trade.neutral == (p.index != 0),
                    "Missing or misaligned live print");
            ++prints;
        });
        require(prints == 2 * (last - first + 1), "Wrong print count after rollover");
        std::array<Market::PriceVolume, 1> profile{};
        std::array<std::int64_t, 1> neutral{};
        market.session_profile_until(first, 100, profile);
        market.session_neutral_until(first, 100, neutral);
        require(profile[0][1] == (first + 1) * 7 && neutral[0] == (first + 1) * 3,
                "Live profile included future prints or dropped expired trades");
        must_throw<std::out_of_range>([&] { market.visitTrades(first - 1, last, [](const auto&) {}); });
    };
    require(market.first() == 999, "Live window did not roll");
    checkRange();
    market.trimHistory(market.historyBytes() / 3);
    require(market.first() > 1024, "Live budget did not release old blocks");
    checkRange();
}

void check_snapshot_ownership() {
    Market market;
    auto c = example();
    c.bid = 14000;
    c.ask = 14001;
    c.extra_bids = {{13760, 125.f}};
    c.extra_asks = {{14250, 130.f}};
    const auto* trades = c.trades.data();
    const auto* bids = c.extra_bids.data();
    const auto* asks = c.extra_asks.data();
    market.append(std::move(c));
    const auto& stored = market.at(0);
    require(stored.trades.data() == trades && stored.extra_bids.data() == bids &&
            stored.extra_asks.data() == asks, "Rvalue append made a deep copy");
    const Market pinned = market;
    auto empty = example();
    empty.trades.clear();
    for (int i = 0; i < Market::capacity; ++i) market.append(empty);
    require(market.first() == 1 && pinned.at(0).depth(13760) == 125.f &&
            pinned.at(0).depth(14250) == 130.f && pinned.at(0).trades.size() == 4 &&
            pinned.volume(102, true) == 14 && market.volume(102, true) == 0,
            "Ring rollover modified a retained snapshot or its aggregate");
}

void check_demo() {
    bm::test::TestMarket market;
    bm::test::TestMarket replay;
    require(market.first() == 0 && market.last() == bm::test::TestMarket::warmup - 1, "Prefill");
    require(market.tick_size() == 0.01 && market.decimals() == 2 && market.heat_scale() == 3200 &&
            market.at(0).bid == bm::test::TestMarket::start_bid,
            "Instrument metadata");
    std::map<int, std::array<int, 2>> totals;
    std::map<int, std::array<std::int64_t, 2>> session;
    int changes = 0;
    int large = 0;
    int walls = 0;
    for (std::int64_t i = 0; i < 2 * Market::capacity + 13; ++i) {
        if (i > market.last()) {
            market.advance();
            replay.advance();
        }
        const auto& c = market.at(i);
        const auto& r = replay.at(i);
        require(c.bid == r.bid && c.ask == r.ask && c.bids == r.bids && c.asks == r.asks &&
                c.trades.size() == r.trades.size(), "Non-deterministic order book");
        require(c.ask == c.bid + 1, "Unexpected demo spread");
        if (i > 0 && market.at(i - 1).bid != c.bid) ++changes;
        for (int level = 0; level < Column::levels; ++level) {
            const auto bid = c.depth(c.bid - level);
            const auto ask = c.depth(c.ask + level);
            require(bid > 0 && ask > 0 && std::isfinite(bid) && std::isfinite(ask), "Demo level");
            if (bid > 1600 || ask > 1600) ++walls;
        }
        for (std::size_t j = 0; j < c.trades.size(); ++j) {
            const auto& trade = c.trades[j];
            const auto& other = r.trades[j];
            require(trade.size > 0 && trade.price == other.price && trade.size == other.size &&
                    trade.buy == other.buy, "Invalid or non-deterministic print");
            require(trade.size % bm::test::TestMarket::demo_block == 0, "Demo quantity must be shares");
            session[trade.price][trade.buy] += trade.size;
            if (trade.size >= 300) ++large;
        }
    }
    require(changes > 0 && large > 0 && walls > 0, "Demo lacks price changes, large prints or walls");
    require(market.last() - market.first() + 1 == Market::capacity, "Eviction");
    must_throw<std::out_of_range>([&] { (void)market.at(market.first() - 1); });
    must_throw<std::out_of_range>([&] { (void)market.at(market.last() + 1); });
    for (auto i = market.first(); i <= market.last(); ++i) {
        for (const auto& trade : market.at(i).trades) totals[trade.price][trade.buy] += trade.size;
    }
    for (const auto& [price, expected] : totals) {
        require(market.volume(price, false) == expected[0] && market.volume(price, true) == expected[1],
                "Rolling profile diverged from retained trades");
    }
    for (const auto& [price, expected] : session) {
        require(market.session_volume(price, false) == expected[0] &&
                market.session_volume(price, true) == expected[1], "Session profile diverged");
    }
}
} // namespace

int main() {
    try {
        check_depth();
        check_depth_history();
        check_depth_event_order();
        check_feed();
        check_historical_profile();
        check_history_budget();
        check_live_index();
        check_snapshot_ownership();
        check_demo();
        std::cout << "Depth, feed, simulation, rolling and historical session profile checks passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
