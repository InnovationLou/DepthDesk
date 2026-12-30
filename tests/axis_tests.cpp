#include "workspace.hpp"
#include "bubbles.hpp"
#include "replay.hpp"
#include <iostream>
#include <stdexcept>

namespace {
using namespace bm;
using Seq = std::int64_t;

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

Column quote(int bid) {
    Column c;
    c.bid = bid;
    c.ask = bid + 2;
    c.bids.front() = c.asks.front() = 100;
    c.extra_bids.emplace_back(1, 40000.f);
    c.extra_asks.emplace_back(900000, 100.f);
    return c;
}

bool fits(const View& v, double height, int tick) {
    return std::abs((tick - v.center) * v.row) < .5 * height;
}

void heatScale() {
    Workspace w(Source::Replay);
    w.layout.update({1440, 938}, w.view);
    for (int i = 0; i < 80; ++i) {
        auto c = quote(22000);
        c.bids.fill(100);
        c.asks.fill(100);
        c.extra_bids.emplace_back(21870, 2000.f);
        c.extra_asks.insert(c.extra_asks.begin(), {22200, 4020.f});
        w.market.append(std::move(c));
    }
    w.latest(true);
    w.prepareView();
    check(w.market.heat_scale()==200, "Offscreen liquidity leaked into heat scale");
    w.selectAxis(AxisMode::Manual);
    w.view.row = 1;
    w.prepareView();
    check(w.market.heat_scale()==4200, "Heat scale ignored visible sparse orders");
    w.market.append(quote(22000));
    w.latest(false);
    w.prepareView();
    check(w.market.heat_scale()==4200, "Heat scale used only the latest quote");
}

void liveTimeAxis() {
    Workspace w;
    w.layout.update({1441, 938}, w.view);
    const auto book = quote(3800);
    constexpr int count = 36000;
    for (int i = 0; i < count; ++i) w.market.append(book);
    w.latest(true);
    const auto allVisible = [&] {
        return w.view.right == w.market.head() &&
               std::abs(w.view.right + 1 - w.width() / w.view.step - w.market.first()) < 1.e-6;
    };
    for (int i = 0; i < 24; ++i) w.action(ZoomOut);
    check(w.follow && allVisible(), "Minus button failed to show one hour");
    w.layout.update({820, 560}, w.view);
    w.prepareView();
    check(allVisible(), "Resizing hid the beginning of live history");
    w.zoom(140, 220, 5, false);
    const auto pointed = w.view.right + 1 - (w.layout.plot.right - 140) / w.view.step;
    check(!w.follow && std::abs(pointed - 140 * count / w.width()) < 1.e-6,
          "Could not zoom straight into early live data from the overview");
    w.restoreZoom(false);
    check(allVisible(), "Undo did not restore the overview");
    w.action(Pause);
    const auto fixed = w.position();
    w.market.append(book);
    w.onData();
    check(w.view.right == fixed.right && w.view.step == fixed.step, "Paused overview drifted");
    w.zoom(140, 220, 5, false);
    check(!w.follow && w.view.right < count / 2, "Lost historical zoom anchor");
    w.pan(-w.width());
    check(std::abs(w.view.right + 1 - w.width()/w.view.step) < 1.e-6, "Panned before history");
    const auto previous = w.position();
    const float y = w.layout.bounds.bottom - 8;
    w.press(30, y);
    w.move(550, y);
    w.drag = Drag::None;
    check(w.paused && allVisible(), "Dragging the time axis failed to fit all live frames");
    w.restoreZoom(false);
    check(w.view.step == previous.step && w.view.right == previous.right, "Lost previous live window");
    w.restoreZoom(true);
    check(allVisible(), "Redo lost the live overview");
    w.action(Pause);
    w.market.trimHistory(w.market.historyBytes() / 2);
    w.onData();
    check(w.market.first() > 0 && allVisible(), "Did not fit the surviving history");
    w.prepareView();
}

void interactions() {
    Workspace w(Source::Replay);
    auto& v = w.view;
    w.layout.update({1440, 938}, v);
    for (int i = 0; i < 90; ++i) w.market.append(quote(22000));
    w.latest(true);
    w.prepareView();
    check(v.row == PriceAxis::defaultRow && v.center == 22001, "Distant liquidity changed scale");
    auto jump = quote(22700);
    jump.trades.push_back({21700, 1, false, true});
    w.market.append(std::move(jump));
    w.onData();
    w.prepareView();
    check(v.row < 1 && fits(v,w.height(),21700) && fits(v,w.height(),22702), "Lost price during jump");
    bubbles::Layout dots;
    dots.build(w.market, 0, 90, v.step, v.row, 1);
    check(dots.dots.size() == 1 && dots.dots[0].radius >= 2 && dots.dots[0].neutralCount == 1,
          "Compressed scale hid neutral odd lot");
    w.selectAxis(AxisMode::Trades);
    check(v.center == 21700 && v.row == PriceAxis::defaultRow, "Trade range included quote");
    w.selectAxis(AxisMode::Fit);
    const float y = w.layout.plot.top + 100;
    const auto price = [&] { return v.center + (w.layout.plot.top + w.height()/2 - y) / v.row; };
    const double anchor = price();
    w.zoom(800, y, 2., true);
    w.prepareView();
    check(std::abs(price()-anchor)<1e-6 && v.axisMode==AxisMode::Bbo, "Scale pivot moved");
    const double row = v.row;
    w.market.append(quote(24000));
    w.prepareView();
    check(row == v.row && fits(v,w.height(),24002), "Fixed zoom lost best ask");
    w.selectAxis(AxisMode::Manual);
    const double center = v.center;
    w.market.append(quote(20000));
    w.prepareView();
    check(center == v.center && row == v.row && v.right == 92, "Manual mode affected time follow");
    w.latest(false);
    w.prepareView();
    check(center == v.center && row == v.row, "Seek reset manual axis");
    w.action(Latest);
    w.prepareView();
    check(v.axisMode == AxisMode::Fit && fits(v,w.height(),20000), "Home did not restore fit");
    w.zoom(400, y, 10., false);
    check(w.follow && v.right == 92, "Streaming time zoom detached");
    // A historical viewport must never fit against the unseen jump or trade.
    v.step = w.width()/40;
    w.pan(-30 * v.step);
    w.prepareView();
    check(v.center == 22001 && v.row == PriceAxis::defaultRow, "Fitted future data");
    w.selectAxis(AxisMode::Trades);
    check(v.center == 22001, "No-trade fallback failed");
    w.action(Latest);
    w.selectAxis(AxisMode::Last);
    check(fits(v,w.height(),21700), "Last trade did not survive a quote-only frame");
    w.selectAxis(AxisMode::Fit);
    const double wide = v.row;
    for (int i = 0; i < 40; ++i) {
        w.market.append(quote(20000));
        w.prepareView();
    }
    check(v.row > wide && v.row < PriceAxis::defaultRow, "Shrink should be gradual");
    w.latest(false);
    w.prepareView();
    check(v.row == PriceAxis::defaultRow && v.center == 20001, "Seek kept old range");
}

// Optional local CSV arguments exercise every 100 ms interval and skipped
// renders at high replay speeds. CTest never needs a downloaded dataset.
void audit(const std::filesystem::path& path) {
    Workspace w(Source::Replay);
    w.layout.update({1440, 938}, w.view);
    Replay replay;
    replay.open(path);
    replay.seek(w.market, 0);
    w.latest(true);
    w.view.step = w.width() / 1100.;
    PriceAxis fastAxis;
    View fast = w.view;
    Seq count = 0, visible = 0;
    double minRow = PriceAxis::defaultRow;
    do {
        w.prepareView();
        const Seq last = w.market.last();
        const bool batch = last % 16 == 0 || last + 1 == replay.size();
        if (batch) {
            fast.right = static_cast<double>(last);
            fastAxis.adjust(w.market, fast, w.width(), w.height(), true);
        }
        minRow = std::min(minRow, w.view.row);
        count += w.market.at(last).trades.size();
        const Seq first = std::max(w.market.first(), static_cast<Seq>(std::floor(w.view.right + 1 - w.width()/w.view.step)));
        visible = 0;
        const auto inView = [&](int tick) {
            return fits(w.view, w.height(), tick) && (!batch || fits(fast, w.height(), tick));
        };
        for (Seq i = first; i <= last; ++i) {
            const auto& c = w.market.at(i);
            if (c.has_bid()) check(inView(c.bid), "Bid clipped");
            if (c.has_ask()) check(inView(c.ask), "Ask clipped");
            for (const auto& t : c.trades) check(inView(t.price), "Trade clipped");
            visible += c.trades.size();
        }
    } while (replay.step(w.market));
    check(w.market.last() + 1 == replay.size(), "Incomplete replay");
    std::cout << path.filename().string() << " frames=" << replay.size() << " trades=" << count
              << " last_view=" << visible << " min_row=" << minRow << " clipped=0\n";
}
}

int main(int argc, char** argv) {
    try {
        interactions();
        liveTimeAxis();
        heatScale();
        for (int i = 1; i < argc; ++i) audit(argv[i]);
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
