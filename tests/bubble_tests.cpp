#include "test_market.hpp"
#include "bubbles.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <map>
#include <stdexcept>

namespace {
using bm::Market;
using bm::bubbles::Bubble;
using bm::bubbles::Layout;
using Seq = std::int64_t;

void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

void append(Market& market, std::initializer_list<bm::Trade> prints) {
    bm::Column column;
    column.bid = 100;
    column.ask = 101;
    column.bids.front() = column.asks.front() = 100;
    column.trades = prints;
    market.append(column);
}

const Bubble& find(const Layout& layout, int price, Seq first) {
    const auto it = std::find_if(layout.dots.begin(), layout.dots.end(), [&](const Bubble& dot) {
        return dot.price == price && dot.first == first;
    });
    if (it == layout.dots.end()) throw std::runtime_error("Expected bubble missing");
    return *it;
}

void check_zoom_and_clipping() {
    Market market;
    append(market, {{100, 60, true}, {100, 10, false}, {101, 24, true}});
    append(market, {{100, 20, true}, {100, 10, false}, {101, 42, false}});
    append(market, {{100, 500, false}});
    append(market, {});

    Layout layout;
    layout.build(market, 0, 1, 1.08, 10.5, 1.f);
    require(layout.dots.size() == 2, "Nearby prints at the same price should merge");
    const auto& merged = find(layout, 100, 0);
    require(merged.buys == 80 && merged.sells == 20 && merged.last == 1 &&
            merged.buyCount == 2 && merged.sellCount == 2, "Lost direction, count or right boundary");
    require(std::abs(merged.center - .8) < 1e-6, "Time must be share weighted");
    const auto& other = find(layout, 101, 0);
    require(other.buys == 24 && other.sells == 42, "Adjacent prices must remain separate");

    layout.build(market, 0, 1, 32., 10.5, 1.f);
    require(layout.dots.size() == 4, "Horizontal zoom must split the two columns");
    const auto& first = find(layout, 100, 0);
    const auto& second = find(layout, 100, 1);
    require(first.buys == 60 && first.sells == 10 && first.center == .5 &&
            second.buys == 20 && second.sells == 10 && second.center == 1.5,
            "Zoom changed per-column prints or their positions");
    layout.build(market, 1, 1, .18, 3., 1.f);
    const auto& clipped = find(layout, 100, 1);
    require(clipped.buys == 20 && clipped.sells == 10 && layout.dots.size() == 2,
            "Partial bucket leaked trades from outside the viewport");
    layout.build(market, 3, 3, 1.08, 10.5, 1.f);
    require(layout.dots.empty(), "A blank interval retained old bubbles");
}

void check_hit_cycle() {
    Market market;
    append(market, {{100, 600, false}, {101, 800, true}, {99, 1200, false}});
    Layout layout;
    layout.build(market, 0, 0, 1.08, 3., 2.f);
    require(layout.dots.size() == 3, "Vertical compression combined distinct prices");
    require(layout.dots.front().total() == 1200 && layout.dots.back().total() == 600,
            "Large trades must be painted before smaller ones");
    // Three overlapping hits distinguish forward from reverse cycling.
    for (int cycle : {0, 1, 2, 3, -1, -2, -3}) {
        layout.hit(.5, 100.4, cycle);
        const auto* dot = layout.selected();
        constexpr int expected[] = {100, 101, 99};
        require(layout.hits.size() == 3 && dot && dot->price == expected[(cycle + 3) % 3],
                "Cycling must wrap among all hits in nearest-first order");
    }
    layout.hit(.5, 100.5, 0);
    require(layout.selected() && layout.selected()->price == 100, "Tied hit should take the topmost circle");
    layout.hit(.5, 100.6, 0);
    require(layout.selected() && layout.selected()->price == 101, "Pointer movement did not select the nearer hit");
    layout.hit(100., 100., 1);
    require(layout.hits.empty() && !layout.selected(), "Stale hover after leaving all circles");
}

void check_individual_prints() {
    Market m;
    bm::Column c;
    c.trades = {{21987,100,false,true}, {21987,100,false,true}, {21968,9,true}};
    c.eventSource = bm::EventSource::Futu;
    c.openBid = c.bid = 21948;
    c.openAsk = c.ask = 22026;
    c.bids[0] = c.asks[0] = 100;
    c.events = {{1262915,1,c.bid,c.ask,0,0,'T'},
                {1298591,2,c.bid,c.ask,1,0,'T'},
                {6500000,0,c.bid,c.ask,-1,0,'L'},
                {6518757,3,c.bid,c.ask,2,0,'T'}};
    m.append(c);
    Layout l;
    l.build(m,0,0,2.5,1.,1.f);
    require(l.dots.size()==2 && find(l,21987,0).total()==200,"Default grouping lost volume");
    l.build(m,0,0,2.5,1.,1.f,true);
    require(l.dots.size()==3,"Individual prints merged");
    l.hit(.01262915,21987,0);
    require(l.hits.size()==2 && l.selected()->tradeIndex==0 && l.selected()->tick()==21987 &&
            std::abs(l.selected()->center-.01262915)<1e-10, "Original execution lost price or push time");
    l.hit(.01262915,21987,1);
    require(l.selected()->tradeIndex==1, "Overlapping raw trades could not be cycled");
    const auto& buy = find(l,21968,0);
    require(std::abs(buy.center-.06518757)<1e-10 && buy.buys==9,"Trade not at its push time");
    c.events.clear();
    c.eventSource = bm::EventSource::None;
    m.append(c);
    l.build(m,1,1,2.5,1.,1.f,true);
    require(l.dots.size()==3 && l.dots[0].center==1.5 && l.dots[0].tick()==21987,
            "Snapshot-only trades must be centered in the frame");
}

void check_rollover() {
    Market market;
    for (int i = 0; i < Market::capacity + 1; ++i) append(market, {{100, 5, true}});
    Layout layout;
    layout.build(market, market.first(), market.first() + 2, 1.08, 10.5, 1.f);
    const auto& dot = find(layout, 100, market.first());
    require(layout.dots.size() == 1 && dot.buys == 15 && dot.buyCount == 3,
            "Grouping accessed an expired column or included future volume");
    layout.hit(dot.center, dot.price, 0);
    require(layout.selected(), "Expected a hit on the bubble centre");
    layout.build(market, market.first() + 1, market.first() + 2, 1.08, 10.5, 1.f);
    const auto& clipped = find(layout, 100, market.first() + 1);
    require(!layout.selected() && clipped.buys == 10 && clipped.buyCount == 2 && clipped.center == 3.,
            "Panning retained an old hit or shifted the visible centre");
}

void check_wide_history() {
    // A 14.55 DIP maximum span at this scale fits in a 4096-frame block.
    constexpr double step = .004;
    Market market(Market::liveCapacity);
    for (int i = 0; i < 4096; ++i) {
        if (i == 255 || i == 256 || i == 4095) append(market, {{100, 20, true}});
        else append(market, {});
    }
    bm::Column c;
    c.eventSource = bm::EventSource::Futu;
    c.openBid = c.bid = 100;
    c.bids[0] = 200;
    c.trades = {{100, 10, false}, {100, 40, false, true}, {100, 20, true}};
    c.events = {{25000000, 1, 100, 0, 0, 0, 'T', 0},
                {50000000, 2, 100, 0, 1, 0, 'T', 0},
                {75000000, 3, 100, 0, 2, 0, 'T', 0}};
    market.append(c);

    Layout layout;
    layout.build(market, 0, 4096, step, 10.5, 1.f);
    const auto& first = find(layout, 100, 255);
    require(layout.dots.size() == 3 && first.last == 256 && first.buys == 40 &&
            first.center == 256., "Wide view split a bubble at the old 256-frame boundary");
    const auto& last = find(layout, 100, 4096);
    require(find(layout, 100, 4095).total() == 20 && last.buys == 20 &&
            last.sells == 10 && last.neutral == 40 && last.neutralCount == 1,
            "Block transition lost or split prints sharing the first frame");
    layout.build(market, 255, 256, step, 10.5, 1.f, false, 255.8, 256.1);
    require(layout.dots.size() == 1 && layout.dots.front().buys == 40,
            "Frame-only prints were clipped at invented subframe times");
    for (bool individual : {false, true}) {
        layout.build(market, 4096, 4096, step, 10.5, 1.f, individual, 4096.5, 4096.75);
        const auto& clipped = find(layout, 100, 4096);
        require(layout.dots.size() == 1 && clipped.total() == 40 && clipped.neutral == 40 &&
                clipped.center == 4096.5 && clipped.tradeIndex == (individual ? 1 : -1),
                "Event-time clipping changed the selected print or included the right edge");
    }
}

struct Totals {
    Seq buys{}, sells{}, buyCount{}, sellCount{};
    bool operator==(const Totals&) const = default;
};

void check_conservation() {
    bm::test::TestMarket market;
    Layout layout;
    for (const auto first : {Seq{0}, Seq{2550}, Seq{3071}}) {
        std::map<int, Totals> expected;
        for (Seq i = first; i <= market.last(); ++i) {
            for (const auto& trade : market.at(i).trades) {
                auto& sum = expected[trade.price];
                (trade.buy ? sum.buys : sum.sells) += trade.size;
                ++(trade.buy ? sum.buyCount : sum.sellCount);
            }
        }
        for (const auto step : {.001, .18, 1.08, 32.}) {
            for (const auto scale : {.5f, 1.f, 2.f}) {
                layout.build(market, first, market.last(), step, step < 1 ? 3. : 10.5, scale);
                std::map<int, Totals> actual;
                for (const auto& dot : layout.dots) {
                    require(first <= dot.first && dot.first <= dot.last && dot.last <= market.last() &&
                            dot.first + .5 <= dot.center && dot.center <= dot.last + .5 &&
                            dot.radius > 0 && std::isfinite(dot.radius), "Invalid bubble geometry");
                    auto& sum = actual[dot.price];
                    sum.buys += dot.buys;
                    sum.sells += dot.sells;
                    sum.buyCount += dot.buyCount;
                    sum.sellCount += dot.sellCount;
                }
                require(actual == expected, "Aggregation changed shares or print counts by price and side");
            }
        }
    }

    Market large;
    append(large, {{100, 1500000000, true}, {100, 1500000000, true}, {100, 600, false}});
    layout.build(large, 0, 0, 1.08, 10.5, 1.f);
    const auto& dot = find(layout, 100, 0);
    require(dot.buys == 3000000000LL && dot.sells == 600 && dot.center == .5,
            "Aggregated shares overflowed a signed 32-bit count");
    append(large, {{101, 30, false, true}, {101, 40, true}, {101, 20, false}});
    layout.build(large, 1, 1, 1.08, 10.5, 1.f);
    const auto& mixed = find(layout, 101, 1);
    require(mixed.total() == 90 && mixed.buys == 40 && mixed.sells == 20 &&
            mixed.neutral == 30 && mixed.neutralCount == 1 && mixed.sellCount == 1,
            "Neutral shares were misclassified");
}
} // namespace

int main() {
    try {
        check_zoom_and_clipping();
        check_hit_cycle();
        check_individual_prints();
        check_rollover();
        check_wide_history();
        check_conservation();
        std::cout << "Bubble grouping, zoom, hit cycling and volume conservation passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
