#pragma once

#include "chart.hpp"
#include "market.hpp"
#include "price_axis.hpp"
#include "heat_scale.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>

namespace bm {

enum Action { None, Heat, Trades, Quotes, Volume, Filter, Bubbles, DotStyle, ZoomOut, ZoomIn,
              Pause, Latest, PriceMode, Search, Connect, Record, AutoRecord, OpenFileAction,
              OneStep, Speed, Seek, Timing, ActionCount };
enum class Drag { None, Pan, Scale, PricePan, Time, Filter, Bubbles, Seek };
enum class Source { Futu, Replay };

struct Layout {
    static constexpr float tabTop = 91.f, chartTop = 127.f;
    D2D1_RECT_F bounds{}, plot{};
    std::array<D2D1_RECT_F, ActionCount> buttons{};
    bool compact = false;

    void update(D2D1_SIZE_F size, const View& view, bool live = true) {
        const float w = size.width;
        bounds = D2D1::RectF(0, chartTop, w, size.height - 27);
        plot = Chart::plot(bounds, view);
        buttons[PriceMode] = D2D1::RectF(plot.right, bounds.top, plot.right + Chart::priceWidth, plot.top);
        buttons[Timing] = D2D1::RectF(w - 170, bounds.bottom + 3, w - 9, bounds.bottom + 25);
        compact = w < 1160;
        float x = compact ? 268.f : 350.f;
        for (auto id : {Heat, Trades, Quotes, Volume}) {
            buttons[id] = D2D1::RectF(x, 10, x + (compact ? 52 : 79), 39);
            x = buttons[id].right + 4;
        }
        const float left = x + (compact ? 46 : 64), right = x + (compact ? 127 : 181);
        if (w >= 1340) {
            buttons[Filter] = D2D1::RectF(left, 10, right, 39);
            buttons[Bubbles] = D2D1::RectF(left + 182, 10, right + 182, 39);
        } else {
            buttons[Filter] = D2D1::RectF(left, 2, right, 24);
            buttons[Bubbles] = D2D1::RectF(left, 24, right, 46);
        }
        const auto b = buttons[Bubbles];
        buttons[DotStyle] = D2D1::RectF(b.left - (compact ? 43 : 62), b.top,
                                        b.left - 3, b.bottom);

        float width = compact ? 70.f : 90.f;
        x = w - 14;
        for (auto id : {Latest, Pause}) {
            buttons[id] = D2D1::RectF(x - width, 10, x, 39);
            x -= width + 6;
        }
        x -= 10;
        for (auto id : {ZoomIn, ZoomOut}) {
            buttons[id] = w >= 880 ? D2D1::RectF(x - 31, 10, x, 39) : D2D1::RectF();
            x -= 35;
        }
        x = 12;
        const auto control = [&](Action id, float buttonWidth) {
            const float ww = compact ? buttonWidth - 10 : buttonWidth;
            buttons[id] = D2D1::RectF(x, 56, x + ww, 84);
            x += ww + 6;
        };
        control(Search, 98);
        control(Connect, 86);
        control(Record, 90);
        if (live) control(AutoRecord, 110);
        else buttons[AutoRecord] = {};
        control(OpenFileAction, 104);
        if (live) {
            buttons[OneStep] = buttons[Speed] = buttons[Seek] = {};
        } else {
            control(OneStep, 58);
            control(Speed, 71);
            // Reserve the full pair of timestamps even at the 800 DIP minimum.
            buttons[Seek] = D2D1::RectF(x + 4, 56, w - 183.f, 84);
        }
    }

    Action hit(float x, float y) const {
        for (unsigned id = 1; id < buttons.size(); ++id) {
            auto b = buttons[id];
            if (x >= b.left && x < b.right && y >= b.top && y < b.bottom)
                return static_cast<Action>(id);
        }
        return None;
    }

    bool onAxis(float x, float y) const {
        return x >= plot.right && y >= plot.top && y < plot.bottom;
    }
    bool onPlot(float x, float y) const {
        return x >= plot.left && x < plot.right && y >= plot.top && y < plot.bottom;
    }
    bool onTime(float x, float y) const {
        return x >= plot.left && x < plot.right &&
               y >= bounds.bottom - Chart::timelineHeight && y < bounds.bottom;
    }
};

// The same interactions drive the native window and the off-screen smoke test.
struct Workspace {
    static constexpr double defaultStep = 1.08;
    static Market newMarket(Source source) {
        return Market(source == Source::Futu ? Market::liveCapacity : Market::capacity);
    }
    Market market;
    View view;
    Layout layout;
    Source source = Source::Futu;
    bool hasData() const { return market.last() >= market.first(); }
    bool held() const { return inspecting || (source == Source::Futu && paused); }
    bool paused = false;
    bool follow = true;
    bool fitLive = false;
    bool inspecting = false;
    PriceAxis priceAxis;
    HeatScale heatScale;
    bool priceMenuOpen = false;
    int priceMenuSelection = -1;
    bool timingMenuOpen = false;
    int timingMenuSelection = -1;
    Drag drag = Drag::None;
    float startX = 0, startY = 0;
    double startRight = 0, startCenter = 0, startRow = 0, startStep = 0;
    bool zoomRecorded = false;
    bool startFollow = false;

    struct Position {
        double right, step, center, row;
        bool follow, fitLive;
        AxisMode axis;
    };
    std::deque<Position> undo, redo;

    Position position() const {
        return {view.right, view.step, view.center, view.row, follow, fitLive, view.axisMode};
    }
    void rememberZoom() {
        if (undo.size() == 64) undo.pop_front();
        undo.push_back(position());
        redo.clear();
    }
    void restoreZoom(bool forward) {
        auto& from = forward ? redo : undo;
        if (from.empty()) return;
        leaveHover();
        auto& to = forward ? undo : redo;
        to.push_back(position());
        const auto previous = from.back();
        from.pop_back();
        view.right = previous.right;
        view.step = previous.step;
        view.center = previous.center;
        view.row = previous.row;
        view.axisMode = previous.axis;
        follow = previous.follow;
        fitLive = previous.fitLive;
        priceAxis.invalidate();
        limit();
        if (previous.axis == AxisMode::Last || previous.axis == AxisMode::Bbo)
            priceAxis.adjust(market, view, width(), height(), follow, true);
    }

    explicit Workspace(Source initial = Source::Futu) : market(newMarket(initial)), source(initial) { latest(true); }

    // Keep the selected group still during Tab inspection, without pausing
    // incoming data or changing a previously selected historical position.
    void cycleHover(int hits, int delta) {
        if (hits < 2 || !view.crosshair || drag != Drag::None || !delta) return;
        inspecting = true;
        view.hoverCycle = static_cast<int>((static_cast<std::int64_t>(view.hoverCycle) + delta) % hits);
        if (view.hoverCycle < 0) view.hoverCycle += hits;
    }
    void leaveHover(bool keepPosition = false) {
        if (inspecting && keepPosition && view.right < market.head())
            follow = false;
        if (inspecting && follow && !(source == Source::Futu && paused))
            view.right = market.head();
        inspecting = false;
        view.hoverCycle = 0;
    }

    double midpoint() const {
        return hasData() ? market.center_tick(static_cast<std::int64_t>(std::ceil(view.right))) : 0;
    }

    void latest(bool resetScale) {
        leaveHover();
        timingMenuOpen = priceMenuOpen = false;
        follow = true;
        view.right = market.head();
        if (resetScale || view.axisMode != AxisMode::Manual) view.center = midpoint();
        if (resetScale) {
            view.axisMode = AxisMode::Fit;
            view.row = PriceAxis::defaultRow;
            view.step = defaultStep;
            fitLive = false;
        }
        heatScale.invalidate();
        priceAxis.invalidate();
    }

    double width() const { return layout.plot.right - layout.plot.left; }
    double height() const { return layout.plot.bottom - layout.plot.top; }
    bool eventData() const { return hasData() && market.at(market.last()).detailed(); }
    int heatInterval() const {
        return eventData() ? view.heatIntervalMs : std::max(view.heatIntervalMs, Market::interval_ms);
    }
    double fitStep(double right) const {
        // Round outwards so a trade at the very first nanosecond stays visible.
        const double span = std::max(1., right + 1. - market.first());
        const double step = width() / span;
        return std::min(defaultStep, width()/step < span ? std::nextafter(step, 0.) : step);
    }
    double minStep() const {
        if (source == Source::Replay || !hasData() || width() <= 0) return .18;
        // A fresh connection may not fill the default viewport yet.
        return fitStep(market.head());
    }
    double maxStep() const { return eventData() ? 262144. : 32.; }

    void setTimeStep(double step) {
        view.step = step;
        fitLive = source == Source::Futu && step == minStep();
        if (fitLive) {
            view.right = market.head();
            follow = true;
        }
    }

    void showLiveHistory() {
        if (source != Source::Futu || !hasData() || width() <= 0) return;
        leaveHover(true);
        if (fitLive && view.right == market.head() && view.step == minStep()) return;
        rememberZoom();
        setTimeStep(minStep());
        limit();
    }

    void focusEvent(double at) {
        if (!eventData() || !std::isfinite(at) || at < market.first() || at > market.head() + 1.) return;
        leaveHover(true);
        rememberZoom();
        paused = true;
        view.individual = view.showTrades = true;
        constexpr double span = 50. / Market::interval_ms;
        setTimeStep(std::clamp(width()/span, minStep(), maxStep()));
        view.right = std::min(market.head(), at - 1. + width() / (2*view.step));
        follow = view.right >= market.head();
        view.axisMode = AxisMode::Fit;
        priceAxis.invalidate();
        prepareView();
    }

    void limit(bool timeGesture = false) {
        if (!hasData()) return;
        const double last = market.head();
        if (source == Source::Futu && width() > 0 && !inspecting) {
            // A paused overview fits up to the frozen right edge on resize.
            if (fitLive && follow) view.step = fitStep(paused ? view.right : last);
            else if (!paused) view.step = std::max(view.step, minStep());
        }
        // Keep history visible when old frames expire or the window grows.
        const double first = static_cast<double>(market.first());
        const double lower = std::min(last, eventData() ? first - .99999999 : first);
        const double minRight = std::min(last, std::max(lower, first + width()/view.step - 1));
        if (inspecting && view.right < lower) leaveHover();
        view.right = held() ? std::clamp(view.right, timeGesture ? minRight : lower, last) :
                     follow ? last : std::clamp(view.right, minRight, last);
        if (timeGesture && source == Source::Futu) {
            follow = view.right >= last;
            if (!follow) fitLive = false;
        }
        // The visible range can be much wider than the dense 128-cent book.
        // In manual mode the user's price position must survive new quotes.
        view.center = std::clamp(view.center, 1., 1'000'000'000.);
    }

    void onData() { limit(); }

    void prepareView() {
        limit();
        if (!inspecting && drag != Drag::Scale && drag != Drag::PricePan)
            priceAxis.adjust(market, view, width(), height(), follow);
        heatScale.adjust(market, view, width(), height());
    }

    void selectAxis(AxisMode mode) {
        priceMenuOpen = false;
        if (!hasData()) return;
        leaveHover();
        if (mode != view.axisMode) rememberZoom();
        view.axisMode = mode;
        priceAxis.invalidate();
        if (mode == AxisMode::Bbo || mode == AxisMode::Last)
            view.center = midpoint();
        prepareView();
    }

    void scalePrice(double baseCenter, double baseRow, double row, float anchorY) {
        const double offset = (layout.plot.top + layout.plot.bottom) * .5 - anchorY;
        view.center = baseCenter + offset * (1. / baseRow - 1. / row);
        view.row = row;
        if (view.axisMode == AxisMode::Fit) view.axisMode = AxisMode::Bbo;
        if (view.axisMode == AxisMode::Trades) view.axisMode = AxisMode::Last;
        priceAxis.adjust(market, view, width(), height(), follow, true);
    }

    void zoom(float x, float y, double factor, bool vertical) {
        leaveHover(true);
        if (vertical) {
            const double row = std::clamp(view.row * factor, PriceAxis::minRow, PriceAxis::maxRow);
            if (row == view.row) return;
            rememberZoom();
            scalePrice(view.center, view.row, row, y);
        } else {
            const double offset = layout.plot.right - x;
            const double step = std::clamp(view.step * factor, minStep(), maxStep());
            if (step == view.step) return;
            rememberZoom();
            // Zoom into the pointed interval from an overview. Normal live
            // playback and the +/- controls stay anchored to the latest book.
            if (!follow || paused || fitLive) {
                view.right += offset * (1. / step - 1. / view.step);
                follow = view.right >= market.head();
            }
            setTimeStep(step);
        }
        limit(!vertical);
    }

    void pan(double dip) {
        leaveHover(true);
        view.right += dip / view.step;
        follow = view.right >= market.head();
        limit(true);
    }

    void togglePrints() {
        leaveHover();
        view.individual = !view.individual;
        view.showTrades = true;
    }

    void action(Action a) {
        switch (a) {
        case Heat:   view.showHeat = !view.showHeat; break;
        case Trades: view.showTrades = !view.showTrades; break;
        case DotStyle: view.dots3D = !view.dots3D; view.showTrades = true; break;
        case Quotes: view.showQuotes = !view.showQuotes; break;
        case Volume: view.showVolume = !view.showVolume; break;
        case Pause:  paused = !paused; break;
        case Latest:
            if (view.axisMode == AxisMode::Manual) view.axisMode = AxisMode::Fit;
            latest(false);
            break;
        case PriceMode:
            timingMenuOpen = false;
            priceMenuOpen = !priceMenuOpen;
            priceMenuSelection = static_cast<int>(view.axisMode);
            view.crosshair = false;
            break;
        case ZoomIn:
        case ZoomOut:
            zoom(layout.plot.right - (follow ? 0.f : static_cast<float>(width()/2)),
                 0, a == ZoomIn ? 1.25 : .8, false);
            break;
        default: break;
        }
        layout.plot = Chart::plot(layout.bounds, view);
    }

    void press(float x, float y, bool shift = false) {
        leaveHover(layout.onPlot(x, y));
        const auto id = layout.hit(x, y);
        if (id == Filter) drag = Drag::Filter;
        else if (id == Bubbles) drag = Drag::Bubbles;
        else if (id != None) action(id);
        else if (layout.onAxis(x, y)) drag = shift ? Drag::PricePan : Drag::Scale;
        else if (layout.onTime(x, y)) drag = Drag::Time;
        else if (layout.onPlot(x, y)) drag = Drag::Pan;
        startX = x;
        startY = y;
        startRight = view.right;
        startCenter = view.center;
        startRow = view.row;
        startStep = view.step;
        startFollow = follow;
        zoomRecorded = false;
        move(x, y);
    }

    void move(float x, float y) {
        if (x != view.mouseX || y != view.mouseY) leaveHover();
        view.mouseX = x;
        view.mouseY = y;
        view.crosshair = hasData() && !priceMenuOpen && !timingMenuOpen && drag == Drag::None && layout.onPlot(x, y);
        if (drag == Drag::Pan || drag == Drag::PricePan) {
            const auto dx = x - startX, dy = y - startY;
            const bool horizontal = drag == Drag::Pan && std::abs(dx) > std::max(3.f, std::abs(dy) * .15f);
            if (horizontal) {
                view.right = startRight - dx / view.step;
                follow = view.right >= market.head();
            } else {
                follow = startFollow;
                if (!follow) view.right = startRight;
            }
            if (zoomRecorded || std::abs(dy) > (drag == Drag::PricePan ? 0.f : std::max(3.f, std::abs(dx)*.12f))) {
                if (!zoomRecorded) { rememberZoom(); zoomRecorded = true; }
                view.axisMode = AxisMode::Manual;
                view.center = startCenter + dy / view.row;
            }
            limit(horizontal);
        } else if (drag == Drag::Scale || drag == Drag::Time) {
            const double row = std::clamp(startRow * std::exp((startY - y) / 135.),
                                          PriceAxis::minRow, PriceAxis::maxRow);
            const double step = std::clamp(startStep * std::exp((startX - x) / 180.), minStep(), maxStep());
            if ((drag == Drag::Scale ? row == view.row : step == view.step)) return;
            if (!zoomRecorded) {
                rememberZoom();
                zoomRecorded = true;
            }
            if (drag == Drag::Scale) scalePrice(startCenter, startRow, row, startY);
            else setTimeStep(step);
            limit(drag == Drag::Time);
        } else if (drag == Drag::Filter || drag == Drag::Bubbles) {
            const auto b = layout.buttons[drag == Drag::Filter ? Filter : Bubbles];
            const float fraction = std::clamp((x - b.left - 6) / (b.right - b.left - 12), 0.f, 1.f);
            if (drag == Drag::Filter) {
                view.heatFloor = .8f * fraction;
                view.showHeat = true;
            } else {
                view.dotScale = .5f + 1.5f * fraction;
                view.showTrades = true;
            }
        }
    }
};

} // namespace bm
