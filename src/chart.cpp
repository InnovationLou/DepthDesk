#include "chart.hpp"
#include "bubbles.hpp"
#include "depth_history.hpp"
#include "market.hpp"

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <map>
#include <numbers>
#include <string>
#include <unordered_map>
#include <vector>

namespace bm {
namespace {

using Microsoft::WRL::ComPtr;
using Seq = std::int64_t;
using Color = std::uint32_t;
using Rect = D2D1_RECT_F;
constexpr Color background = 0x091421, panel = 0x101a27, divider = 0x2b3949;
constexpr Color ink = 0xc9d2df, dim = 0x93a8be, white = 0xf1f6fc;
constexpr Color green = 0x36cfac, red = 0xfd6378, gray = 0xb1bed2;
constexpr float header = 26, timeline = Chart::timelineHeight, priceWidth = Chart::priceWidth;

float width(Rect r) { return r.right - r.left; }
float height(Rect r) { return r.bottom - r.top; }
float mid(Rect r) { return (r.top + r.bottom) * .5f; }

int priceStride(double row) {
    for (int step : {1, 2, 5, 10, 20, 25, 50, 100})
        if (row * step >= 15) return step;
    return 200;
}

std::wstring priceText(int price, const Market& m) {
    wchar_t buf[48];
    swprintf_s(buf, L"%.*f", m.decimals(), price * m.tick_size());
    return buf;
}

std::wstring clockText(Seq ms, bool fine = false) {
    const int t = static_cast<int>((ms / 1000) % 86400);
    wchar_t buf[24];
    swprintf_s(buf, fine ? L"%02d:%02d:%02d.%d" : L"%02d:%02d:%02d",
               t / 3600, t / 60 % 60, t % 60, static_cast<int>(ms / 100 % 10));
    return buf;
}

std::wstring eventTime(Seq ms, int offsetNs, int digits = 9) {
    wchar_t fraction[16];
    swprintf_s(fraction, L".%09d", static_cast<int>(ms % 1000) * 1000000 + offsetNs);
    return clockText(ms) + std::wstring(fraction, digits+1);
}

std::wstring printTime(Seq ms, const BookEvent* event) {
    return event ? eventTime(ms, event->offsetNs) : clockText(ms, true);
}

std::wstring dateText(Seq ms) {
    using namespace std::chrono;
    const year_month_day date{sys_days{days{ms / 86400000}}};
    wchar_t buf[16];
    swprintf_s(buf, L"%04d-%02u-%02u", int(date.year()), unsigned(date.month()), unsigned(date.day()));
    return buf;
}

// Bins occupy [index, index + 1). Price coordinates refer to tick centres.
struct Frame {
    Rect bounds, plot;
    const Market& market;
    const View& v;
    Seq first, last;
    int low, high;

    Frame(Rect area, const Market& m, const View& view)
        : bounds(area), plot(Chart::plot(area, view)), market(m), v(view) {
        first = std::max(m.first(), static_cast<Seq>(std::floor(indexAt(plot.left))));
        last = std::min(m.last(), static_cast<Seq>(std::ceil(v.right)));
        low = static_cast<int>(std::floor(priceAt(plot.bottom)));
        high = static_cast<int>(std::ceil(priceAt(plot.top)));
    }
    double indexAt(float x) const { return v.right + 1 + (x - plot.right) / v.step; }
    double start() const { return indexAt(plot.left); }
    double stop() const { return v.right + 1.; }
    struct HeatSample { Seq index; int ns; };
    // Sample each wall-clock bucket at its last available instant. Never
    // read across a gap, a playback cursor, or the right edge of a paused view.
    HeatSample heatSample(Seq index, int ns) const {
        const int ms = v.heatIntervalMs;
        if (!ms) return {index, ns};
        if (ms > Market::interval_ms) {
            const auto blank = [](const Column& c) {
                return !c.has_bid() && !c.has_ask() && c.events.empty();
            };
            const auto& current = market.at(index);
            if (blank(current)) return {index, ns};
            const Seq stamp = current.timestamp_ms;
            const Seq until = stamp - stamp % ms + ms;
            for (Seq next = stamp + Market::interval_ms; next < until && index < last;
                 next += Market::interval_ms) {
                const auto& following = market.at(index + 1);
                if (following.timestamp_ms != next || blank(following)) break;
                ++index;
            }
            ns = Column::durationNs - 1;
        } else {
            const int unit = ms * 1'000'000;
            ns = (ns / unit + 1) * unit - 1;
        }
        int edge = market.at(index).throughNs;
        if (index == last)
            edge = std::clamp(static_cast<int>(std::llround((stop()-index)*Column::durationNs)), 1, edge);
        return {index, std::min(ns, edge - 1)};
    }
    float xAt(double t) const { return plot.right + static_cast<float>((t - stop()) * v.step); }
    double priceAt(float y) const { return v.center + (mid(plot) - y) / v.row; }
    float x(Seq index) const {
        return plot.right + static_cast<float>((index - v.right - 1) * v.step);
    }
    float x(const bubbles::Bubble& dot) const {
        return plot.right + static_cast<float>((dot.center - v.right - 1) * v.step);
    }
    float y(double tick) const {
        return mid(plot) - static_cast<float>((tick - v.center) * v.row);
    }
};

// Dark, low-contrast background queues leave the bright end for resting walls.
Color ramp(float intensity) {
    if (intensity <= 0) return background;
    intensity = std::pow(intensity, .60f);
    // Give even a single share a visible blue. Keep the cyan-to-red
    // portion of the scale unchanged so large orders retain their meaning.
    if (intensity < .38f)
        intensity = .075f + .305f * std::pow(intensity / .38f, .8f);
    struct Stop { float level; Color color; };
    constexpr Stop stops[] = {
        {0.f, background}, {.06f, 0x0c203c}, {.15f, 0x143663}, {.26f, 0x185786},
        {.38f, 0x1c819d}, {.50f, 0x49b2bc}, {.64f, 0xf2d66c},
        {.8f, 0xff993e}, {.95f, 0xf25635}, {1.f, 0xe93932}
    };
    Stop prev = stops[0];
    for (auto next : stops) {
        if (intensity < next.level) {
            const float weight = (intensity - prev.level) / (next.level - prev.level);
            Color result = 0;
            for (int shift : {0, 8, 16}) {
                const int a = (prev.color >> shift) & 255;
                const int b = (next.color >> shift) & 255;
                result |= static_cast<Color>(a + (b - a) * weight + .5f) << shift;
            }
            return result;
        }
        prev = next;
    }
    return prev.color;
}

// Compare the real size against the displayed threshold *before* quantizing.
// Square-root spacing gives small orders more color resolution. Index 0 is
// reserved for empty or filtered prices, even on a very large book.
struct HeatPalette {
    float scale = 0, threshold = 0, factor = 0;
    std::array<Color, 256> colors{};

    HeatPalette() {
        for (unsigned i = 0; i < colors.size(); ++i) {
            const float t = i / 255.f;
            colors[i] = 0xff000000u | ramp(t * t);
        }
    }
    void reset(float ceiling, float minimum) {
        scale = ceiling;
        threshold = minimum;
        factor = 255.f / std::sqrt(std::max(1.f, scale - threshold));
    }
    Color operator()(float shares) const {
        if (shares <= 0 || shares < threshold) return colors.front();
        if (shares >= scale) return colors.back();
        const float bin = std::sqrt(shares - threshold) * factor;
        return colors[std::max(1u, static_cast<unsigned>(bin + .5f))];
    }
};

#include "event_heat.hpp"

// Compressed price rows retain the strongest order at each screen level.
// A live update writes only the extra columns, and expired tiles leave the cache.
class Heatmap {
    EventHeat heatEvents_;
    static constexpr int columns = 512, rows = 128;
    int shift_ = 0; // Each texel spans 2^shift_ consecutive price ticks.
    struct Tile {
        ComPtr<ID2D1Bitmap> bitmap;
        Seq end = 0;
    };
    std::map<std::pair<Seq, int>, Tile> tiles_;
    HeatPalette palette_;
    std::vector<Color> pixels_;
    const Market* source_ = nullptr;
    Seq newest_ = -1;

    bool update(ID2D1RenderTarget* target, const Market& m, Tile& tile, Seq base, int top) {
        const Seq begin = std::max({base, tile.end, m.first()});
        const Seq end = std::min(base + columns, m.last() + 1);
        if (begin >= end) return true;
        if (!tile.bitmap) {
            const auto properties = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            if (FAILED(target->CreateBitmap(D2D1::SizeU(columns, rows), properties,
                                            &tile.bitmap))) return false;
        }
        const UINT n = static_cast<UINT>(end - begin);
        pixels_.resize(n * rows);
        const int bottom = top - (rows << shift_) + 1;
        for (Seq i = begin; i < end; ++i) {
            const Column& c = m.at(i);
            const auto x = static_cast<UINT>(i - begin);
            // Keep thin walls visible when several price levels share one pixel.
            // Walk only the part of each ordered ladder intersecting this tile.
            std::array<float, rows> peak{};
            auto add = [&](int tick, float qty) {
                auto& bin = peak[(top - tick) >> shift_];
                bin = std::max(bin, qty);
            };
            if (c.has_bid()) {
                const int stop = std::min(Column::levels, c.bid - bottom + 1);
                for (int j = std::max(0, c.bid - top); j < stop; ++j)
                    add(c.bid - j, c.bids[j]);
            }
            if (c.has_ask()) {
                const int stop = std::min(Column::levels, top - c.ask + 1);
                for (int j = std::max(0, bottom - c.ask); j < stop; ++j)
                    add(c.ask + j, c.asks[j]);
            }
            for (const auto* side : {&c.extra_bids, &c.extra_asks}) {
                if (side->empty() || side->front().first > top || side->back().first < bottom) continue;
                auto it = std::lower_bound(side->begin(), side->end(), bottom,
                    [](const auto& level, int p) { return level.first < p; });
                for (; it != side->end() && it->first <= top; ++it)
                    add(it->first, it->second);
            }
            for (int y = 0; y < rows; ++y)
                pixels_[y * n + x] = palette_(peak[y]);
        }
        const D2D1_RECT_U dest{static_cast<UINT>(begin - base), 0,
                               static_cast<UINT>(end - base), rows};
        if (FAILED(tile.bitmap->CopyFromMemory(&dest, pixels_.data(), n * sizeof(Color))))
            return false;
        tile.end = end;
        return true;
    }

public:
    void draw(ID2D1RenderTarget* target, const Frame& f) {
        const Market& m = f.market;
        const float threshold = static_cast<float>(f.v.heatThreshold(m.heat_scale()));
        int shift = 0;
        float dx = 96, dy = 96;
        target->GetDpi(&dx, &dy);
        while (shift < 4 && f.v.row * (dy / 96.) * (1 << shift) < 1.) ++shift;
        const int span = rows << shift;
        if (source_ != &m || newest_ > m.last() || threshold != palette_.threshold ||
            palette_.scale != m.heat_scale() || shift != shift_) {
            tiles_.clear();
            shift_ = shift;
            source_ = &m;
            palette_.reset(m.heat_scale(), threshold);
        }
        newest_ = m.last();
        if ((m.at(f.last).detailed() || f.v.heatIntervalMs > Market::interval_ms) &&
            heatEvents_.draw(target, f, palette_, shift_)) return;
        // Sparse real books can contain orders many dollars away. Never build
        // a texture for the empty gap, or retain one after a long vertical pan.
        std::erase_if(tiles_, [&](const auto& entry) {
            const auto [base, price] = entry.first;
            return base + columns <= m.first() || price + 2 * span < f.low || price > f.high + span;
        });

        const float half = static_cast<float>(f.v.row * .5);
        for (Seq base = f.first / columns * columns; base <= f.last; base += columns) {
            const Seq left = std::max(f.first, base), right = std::min(base + columns, f.last + 1);
            // Include the whole bin at both plot edges, anchored to absolute ticks.
            const int margin = (1 << shift_) - 1;
            int low = f.high + margin + 1, high = f.low - margin - 1;
            for (Seq i = left; i < right; ++i) {
                const auto& c = m.at(i);
                if (c.has_bid()) {
                    low = std::min(low, c.extra_bids.empty() ? c.bid - Column::levels + 1 :
                                   c.extra_bids.front().first);
                    high = std::max(high, c.bid);
                }
                if (c.has_ask()) {
                    low = std::min(low, c.ask);
                    high = std::max(high, c.extra_asks.empty() ? c.ask + Column::levels - 1 :
                                    c.extra_asks.back().first);
                }
            }
            low = std::max({low, f.low - margin, 0});
            high = std::min(high, f.high + margin);
            if (low > high) continue;
            const int firstRow = low / span * span;
            for (int p = firstRow; p <= high; p += span) {
                auto& tile = tiles_[{base, p}];
                const int top = p + span - 1;
                if (!update(target, m, tile, base, top)) continue;
                const Rect src{static_cast<float>(left - base), 0,
                               static_cast<float>(right - base), rows};
                const Rect dst{f.x(left), f.y(top) - half, f.x(right), f.y(p) + half};
                target->DrawBitmap(tile.bitmap.Get(), dst, 1,
                                   D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, src);
            }
        }
    }
};

struct Bar {
    double first, end;
    Seq buys, sells;
    Seq neutral = 0;
};

enum Font { normal, compact, label, fontCount };
enum Align { left, center, right };

} // namespace

struct Chart::Impl {
    ID2D1RenderTarget* rt = nullptr;
    IDWriteFactory* write = nullptr;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<ID2D1RadialGradientBrush> spheres[3];
    ComPtr<ID2D1StrokeStyle> dashed;
    ComPtr<IDWriteTextFormat> fonts[fontCount];
    struct Text {
        ComPtr<IDWriteTextLayout> layout;
        float width{}, height{};
    };
    std::unordered_map<std::wstring, Text> layouts[fontCount];
    Heatmap heat;
    std::vector<Bar> bars;
    bubbles::Layout groups;
    Seq tradeCount = 0, clippedTrades = 0, neutralCount = 0;
    std::vector<std::array<Seq, 2>> profileVolume;
    std::vector<Seq> neutralProfile;

    bool init(ID2D1RenderTarget* target, IDWriteFactory* factory) {
        rt = target;
        write = factory;
        if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(white), &brush))) return false;
        rt->GetFactory(&d2d);
        auto stroke = D2D1::StrokeStyleProperties();
        stroke.dashStyle = D2D1_DASH_STYLE_DASH;
        d2d->CreateStrokeStyle(stroke, nullptr, 0, &dashed);
        // Sell, buy, unknown. Never infer a side from the quote.
        for (int side = 0; side < 3; ++side) {
            const D2D1_GRADIENT_STOP stops[] = {
                {0.f, D2D1::ColorF(side == 2 ? 0xffffff : side ? 0x98f684 : 0xff9181)},
                {.25f, D2D1::ColorF(side == 2 ? 0xe5edf8 : side ? 0x62db5c : 0xff6555)},
                {.5f, D2D1::ColorF(side == 2 ? 0xb2c3db : side ? 0x34b73d : 0xe34535)},
                {.8f, D2D1::ColorF(side == 2 ? 0x70829e : side ? 0x19752f : 0x9e291e)},
                {1.f, D2D1::ColorF(side == 2 ? 0x435572 : side ? 0x0a441a : 0x601812)}
            };
            ComPtr<ID2D1GradientStopCollection> colors;
            if (SUCCEEDED(rt->CreateGradientStopCollection(stops, ARRAYSIZE(stops), &colors))) {
                rt->CreateRadialGradientBrush(
                    D2D1::RadialGradientBrushProperties({0, 0}, {0, 0}, 1, 1),
                    colors.Get(), &spheres[side]);
            }
        }
        for (int i = 0; i < fontCount; ++i) {
            if (FAILED(write->CreateTextFormat(i == label ? L"Microsoft YaHei UI" : L"Consolas",
                    nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL, i == compact ? 10.5f : (i == label ? 11.5f : 12.5f),
                    L"zh-CN", &fonts[i]))) return false;
            fonts[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        return true;
    }

    ID2D1SolidColorBrush* color(Color c, float opacity = 1) {
        brush->SetColor(D2D1::ColorF(c, opacity));
        return brush.Get();
    }
    void fill(Rect r, Color c, float opacity = 1) {
        if (width(r) > 0 && height(r) > 0) rt->FillRectangle(r, color(c, opacity));
    }
    void line(float x, float y, float x2, float y2, Color c, float opacity = 1,
              float size = 1, ID2D1StrokeStyle* style = nullptr) {
        rt->DrawLine({x, y}, {x2, y2}, color(c, opacity), size, style);
    }
    void text(const std::wstring& s, float x, float y, Color c = ink,
              Align align = left, Font font = normal) {
        auto& cache = layouts[font];
        if (cache.size() >= 2048) cache.clear();
        auto& item = cache[s];
        if (!item.layout) {
            if (FAILED(write->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()),
                    fonts[font].Get(), 800.f, 40.f, &item.layout))) return;
            DWRITE_TEXT_METRICS metrics{};
            item.layout->GetMetrics(&metrics);
            item.width = metrics.width;
            item.height = metrics.height;
        }
        x -= align == center ? item.width * .5f : (align == right ? item.width : 0);
        rt->DrawTextLayout({x, y - item.height * .5f}, item.layout.Get(), color(c));
    }

    void grid(const Frame& f);
    void quotes(const Frame& f, bool buy);
    void trades(const Frame& f);
    void ball(const bubbles::Bubble& dot, float x, float y, bool shaded);
    void volume(const Frame& f);
    void ladder(const Frame& f);
    void readout(const Frame& f);
    void depthTooltip(const Frame& f, Seq time, int ns, int tick);
    void tooltip(const Frame& f);
    void printTooltip(const Frame& f, const bubbles::Bubble& dot);
};

void Chart::Impl::grid(const Frame& f) {
    const auto p = f.plot;
    const float base = f.bounds.bottom - timeline;
    const int stride = 2 * priceStride(f.v.row);
    for (int tick = f.low; tick <= f.high; ++tick) {
        const float y = f.y(tick);
        if (tick % stride == 0 && y >= p.top && y <= p.bottom)
            line(p.left, y, p.right, y, 0xbad9ff, .105f);
    }
    if (f.v.step >= 100 && f.market.at(f.last).detailed()) {
        int interval = 100000000;
        for (int unit = 1000; unit <= 100000000; unit *= 10) {
            for (int factor : {1,2,5}) {
                if (unit * factor * f.v.step / 1.e8 >= 120) {
                    interval = std::min(interval, unit * factor);
                    break;
                }
            }
        }
        const int digits = interval >= 1000000 ? 3 : 6;
        for (Seq i = f.first; i <= f.last; ++i) {
            const int from = static_cast<int>(std::max(0., f.start()-i) * 1.e8);
            for (int ns = (from+interval-1)/interval*interval; ns < Column::durationNs; ns += interval) {
                const float x = f.xAt(double(i)+ns/1.e8);
                if (x >= p.right) break;
                line(x,p.top,x,base,0xbad9ff,.14f);
                if (x < p.left+56 || x > p.right-56 ||
                    (f.v.crosshair && std::abs(x-f.v.mouseX)<136)) continue;
                text(eventTime(f.market.timestamp_ms(i),ns,digits),x,base+13,dim,center);
            }
        }
        line(p.left, base, p.right, base, divider);
        return;
    }
    int gap = 1;
    for (int n : {2, 5, 10, 20, 50, 100, 150, 300, 600, 1200, 3000,
                  6000, 9000, 18000, 36000, 72000, 108000, 144000, 216000, 432000}) {
        gap = n;
        if (gap * f.v.step >= 94) break;
    }
    const auto elapsed = f.market.timestamp_ms(f.first) / Market::interval_ms;
    for (Seq i = f.first + (gap - elapsed % gap) % gap; i <= f.last; i += gap) {
        const float x = f.x(i);
        line(x, p.top, x, base, 0xbad9ff, .14f);
        line(x, base, x, base + 4, dim, .7f);
        if (f.v.crosshair && f.indexAt(f.v.mouseX) >= f.first &&
            std::abs(x - std::clamp(f.v.mouseX, p.left + 48, p.right - 48)) < 88) continue;
        if (x >= p.left + 40 && x < p.right - 40)
            text(clockText(f.market.timestamp_ms(i), gap < 10), x, base + 13, dim, center);
    }
    line(p.left, base, p.right, base, divider);
}

// Draw long horizontal runs as one step, even when multiple seconds fit a pixel.
void Chart::Impl::quotes(const Frame& f, bool buy) {
    const Color c = buy ? 0x4effc4 : 0xff6778;
    const bool dense = f.market.at(f.last).detailed() && f.v.step < 10;
    const float stroke = dense ? 1.f : 1.45f;
    float x = f.plot.left;
    int price = 0;
    const auto transition = [&](int next, double at) {
        if (next == price || at >= f.stop()) return;
        const float x2 = std::max(f.plot.left, f.xAt(at));
        if (x2 > x && price) line(x, f.y(price), x2, f.y(price), c, .94f, stroke);
        if (at >= f.start() && price && next)
            line(x2, f.y(price), x2, f.y(next), c, dense ? .40f : .85f, stroke);
        x = x2;
        price = next;
    };
    f.market.visitQuotes(f.first, f.last, [&](const Market::Quote& q) {
        transition(buy ? q.bid : q.ask, double(q.frame) + q.offsetNs / 1.e8);
    });
    if (price) line(x, f.y(price), f.plot.right, f.y(price), c, .97f, stroke);
}

// Both sectors share a lighting axis. A full sell disc underneath the buy
// sector avoids seams at the centre and the 12 o'clock start of the arc.
void Chart::Impl::ball(const bubbles::Bubble& dot, float x, float y, bool shaded) {
    const float r = dot.radius;
    const auto circle = D2D1::Ellipse({x, y}, r, r);
    const auto paint = [&](int side) -> ID2D1Brush* {
        if (!shaded || !spheres[side])
            return color(side == 2 ? 0xdbe6f5 : side ? 0x28cf94 : 0xff5359, .96f);
        auto* sphere = spheres[side].Get();
        sphere->SetCenter({x + .54f * r, y - .16f * r});
        sphere->SetRadiusX(1.58f * r);
        sphere->SetRadiusY(1.58f * r);
        sphere->SetOpacity(r < 3.f ? .96f : .86f);
        return sphere;
    };
    const auto wedge = [&](Seq quantity, ID2D1Brush* fillBrush) {
        const double ratio = static_cast<double>(quantity) / static_cast<double>(dot.total());
        const double angle = 2. * std::numbers::pi * ratio;
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(d2d->CreatePathGeometry(&path)) && SUCCEEDED(path->Open(&sink))) {
            sink->BeginFigure({x, y}, D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine({x, y - r});
            const D2D1_POINT_2F end{x + r * static_cast<float>(std::sin(angle)),
                                    y - r * static_cast<float>(std::cos(angle))};
            sink->AddArc(D2D1::ArcSegment(end, {r, r}, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                ratio > .5 ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (SUCCEEDED(sink->Close())) rt->FillGeometry(path.Get(), fillBrush);
        }
    };
    if (dot.sells) rt->FillEllipse(circle, paint(false));
    else if (dot.neutral) rt->FillEllipse(circle, paint(2));
    else rt->FillEllipse(circle, paint(true));
    if (dot.neutral && dot.sells) wedge(dot.buys + dot.neutral, paint(2));
    if (dot.buys && (dot.neutral || dot.sells)) wedge(dot.buys, paint(true));
    rt->DrawEllipse(circle, color(0x020912, .75f), r < 3.f ? .65f : 1.f);
}

void Chart::Impl::trades(const Frame& f) {
    bars.clear();
    if (f.v.showVolume && f.market.at(f.last).detailed()) {
        const double span = 5. / f.v.step;
        f.market.visitTrades(f.first, f.last, [&](const Market::Print& p) {
            const double time = double(p.frame) + p.offsetNs / 1.e8;
            if (time < f.start() || time >= f.stop()) return;
            if (bars.empty() || time >= bars.back().end) {
                const double start = std::floor(time / span) * span;
                bars.push_back({start, start + span, 0, 0});
            }
            auto& bar = bars.back();
            const auto& t = p.trade;
            (t.neutral ? bar.neutral : t.buy ? bar.buys : bar.sells) += t.size;
        });
    } else if (f.v.showVolume) {
        // Bar totals do not depend on the appearance or grouping of the trades.
        const auto step = static_cast<int>(std::max(1., std::round(5. / f.v.step)));
        for (Seq start = f.first / step * step; start <= f.last; start += step) {
            Bar bar{double(std::max(start, f.first)), double(std::min(f.last + 1, start + step)), 0, 0};
            for (Seq i = static_cast<Seq>(bar.first); i < bar.end; ++i)
                for (const auto& t : f.market.at(i).trades)
                    (t.neutral ? bar.neutral : t.buy ? bar.buys : bar.sells) += t.size;
            bars.push_back(bar);
        }
    }
    if (!f.v.showTrades) return;
    tradeCount = clippedTrades = neutralCount = 0;
    groups.build(f.market, f.first, f.last, f.v.step, f.v.row, f.v.dotScale, f.v.individual, f.start(), f.stop());
    for (const auto& dot : groups.dots) {
        const float y = f.y(dot.tick());
        const auto count = dot.buyCount + dot.sellCount + dot.neutralCount;
        tradeCount += count;
        neutralCount += dot.neutralCount;
        if (y + dot.radius < f.plot.top || y - dot.radius > f.plot.bottom) {
            clippedTrades += count;
            continue;
        }
        ball(dot, f.x(dot), y, f.v.dots3D);
    }
    if (f.v.crosshair) groups.hit(f.indexAt(f.v.mouseX), f.priceAt(f.v.mouseY), f.v.hoverCycle);
}

void Chart::Impl::volume(const Frame& f) {
    const Rect p{f.plot.left, f.plot.bottom, f.plot.right, f.bounds.bottom - timeline};
    const float usable = height(p) - 7;
    Seq peak = 1;
    for (const auto& bar : bars) peak = std::max(peak, bar.buys + bar.sells + bar.neutral);
    const float scale = usable / static_cast<float>(peak);
    line(p.left, p.top, p.right, p.top, divider);
    line(p.left, mid(p), p.right, mid(p), dim, .12f);
    rt->PushAxisAlignedClip(p, D2D1_ANTIALIAS_MODE_ALIASED);
    for (const auto& bar : bars) {
        const float x1 = f.xAt(bar.first);
        const float x2 = std::max(x1 + 1, f.xAt(bar.end) - 1);
        const float split = p.bottom - scale * static_cast<float>(bar.sells);
        const float top = split - scale * static_cast<float>(bar.buys);
        if (bar.sells) fill({x1, std::min(split, p.bottom - 1), x2, p.bottom}, red, .8f);
        if (bar.buys) fill({x1, std::min(top, split - 1), x2, split}, green, .8f);
        if (bar.neutral) fill({x1, top - std::max(1.f, scale * static_cast<float>(bar.neutral)),
                              x2, top}, gray, .85f);
    }
    rt->PopAxisAlignedClip();
    text(std::to_wstring(peak), p.right + priceWidth * .5f, p.top + 10, dim, center);
    text(L"0", p.right + priceWidth * .5f, p.bottom - 9, dim, center);
}

void Chart::Impl::ladder(const Frame& f) {
    const auto p = f.plot;
    const auto b = f.bounds;
    const auto& m = f.market;
    Column partial;
    const auto& closing = m.at(f.last);
    const auto& book = closing.atEdge(f.stop() - f.last, partial);
    const float axis = p.right, cob = axis + priceWidth;
    const float profile = std::round(cob + (b.right - cob) * .44f);
    const float halfRow = static_cast<float>(f.v.row * .5);
    const bool roomy = f.v.row >= 13;
    const Font font = roomy ? normal : compact;
    const int priceStep = priceStride(f.v.row);
    // A quantity on an arbitrary stride can appear to refer to a nearby
    // labelled price. Keep compressed COB/SVP numbers on the price grid.
    const int sizeStep = f.v.row >= 10 ? 1 : priceStep;
    const float barHalf = std::max(.55f, halfRow - .5f);
    float bidY = f.y(book.bid), askY = f.y(book.ask);
    if (book.has_bid() && book.has_ask() && bidY - askY < 14.f) {
        const float middle = (bidY + askY) * .5f;
        bidY = middle + 7;
        askY = middle - 7;
    }
    const auto nearCursor = [&](float y) {
        return f.v.crosshair && std::abs(y - std::clamp(f.v.mouseY, p.top + 9, p.bottom - 9)) < 15;
    };
    const auto nearBest = [&](float y, float gap) {
        return (book.has_bid() && std::abs(y - bidY) < gap) ||
               (book.has_ask() && std::abs(y - askY) < gap);
    };
    // Use the time at the right edge for both COB and SVP.
    profileVolume.resize(f.high - f.low + 1);
    m.session_profile_until(f.last, f.low, profileVolume);
    neutralProfile.resize(profileVolume.size());
    m.session_neutral_until(f.last, f.low, neutralProfile);
    for (std::size_t j = book.trades.size(); j < closing.trades.size(); ++j) {
        const auto& t = closing.trades[j];
        if (t.price < f.low || t.price > f.high) continue;
        (t.neutral ? neutralProfile[t.price-f.low] : profileVolume[t.price-f.low][t.buy]) -= t.size;
    }
    float maxDepth = 1, maxVolume = 1;
    for (int tick = f.low; tick <= f.high; ++tick) {
        maxDepth = std::max(maxDepth, book.depth(tick));
        const auto [sells, buys] = profileVolume[tick - f.low];
        maxVolume = std::max(maxVolume, static_cast<float>(buys + sells + neutralProfile[tick - f.low]));
    }

    fill({axis, p.top, cob, p.bottom}, 0x14202e);
    fill({cob, p.top, b.right, p.bottom}, 0x0e1722);
    rt->PushAxisAlignedClip({axis, p.top, b.right, p.bottom}, D2D1_ANTIALIAS_MODE_ALIASED);
    for (int tick = f.low; tick <= f.high; ++tick) {
        const float y = f.y(tick);
        const bool buy = book.has_bid() && tick <= book.bid;
        const bool best = (book.has_bid() && tick == book.bid) || (book.has_ask() && tick == book.ask);
        const Color side = buy ? green : red;
        const float top = y - halfRow, bottom = y + halfRow;
        const float depth = book.depth(tick);
        const auto [sells, buys] = profileVolume[tick - f.low];
        if (tick % (priceStep * 2) == 0)
            fill({axis, top, b.right, bottom}, 0x9ebedf, .05f);
        const bool fullLabel = y >= p.top + 7 && y <= p.bottom - 7;
        if (fullLabel && tick > 0 && tick % priceStep == 0 && !best && !nearCursor(y) && !nearBest(y, 14))
            text(priceText(tick, m), axis + priceWidth * .5f, y,
                 tick % (priceStep * 2) == 0 ? white : ink, center, normal);
        if (depth > 0) {
            const float length = (profile - cob - 2) * depth / maxDepth;
            fill({cob, top, profile, bottom}, side, best ? .25f : .06f);
            fill({cob, y - barHalf, cob + length, y + barHalf}, side, best ? .72f : .46f);
            if (fullLabel && !best && !nearBest(y, 11) && tick % sizeStep == 0)
                text(std::to_wstring(std::lround(depth)), profile - 6, y, white, right, font);
        }
        const auto neutral = neutralProfile[tick - f.low];
        if (buys + sells + neutral > 0) {
            const float scale = (b.right - profile - 2) / maxVolume;
            const float split = profile + static_cast<float>(buys) * scale;
            fill({profile, y - barHalf, split, y + barHalf}, green, .58f);
            const float redEnd = split + static_cast<float>(sells) * scale;
            fill({split, y - barHalf, redEnd, y + barHalf}, red, .58f);
            fill({redEnd, y - barHalf, redEnd + static_cast<float>(neutral) * scale, y + barHalf}, gray, .58f);
            if (fullLabel && tick % sizeStep == 0)
                text(std::to_wstring(buys + sells + neutral), b.right - 6, y, white, right, font);
        }
    }
    const auto tag = [&](int tick, float y, Color side) {
        const float half = std::max(6.5f, halfRow);
        if (f.y(tick) < p.top || f.y(tick) > p.bottom) return;
        text(std::to_wstring(std::lround(book.depth(tick))), profile - 6, y, white, right, normal);
        if (nearCursor(y)) return;
        fill({axis + 4, y - half, cob, y + half}, side);
        line(axis, f.y(tick), axis + 5, y, side, 1.f, 2.f);
        text(priceText(tick, m), axis + priceWidth * .5f, y, background, center, font);
    };
    if (book.has_bid()) tag(book.bid, bidY, green);
    if (book.has_ask()) tag(book.ask, askY, red);
    rt->PopAxisAlignedClip();

    const float y = b.top + header * .5f;
    const bool hot = f.v.mouseX >= axis && f.v.mouseX < cob &&
                     f.v.mouseY >= b.top && f.v.mouseY < p.top;
    const bool manual = f.v.axisMode == AxisMode::Manual;
    const Color accent = manual ? 0xffca72 : 0x8ed6ff;
    fill({axis + 1, b.top + 1, cob - 1, p.top - 1}, accent, hot ? .24f : .11f);
    text(axisTitle(f.v.axisMode), (axis + cob) * .5f - 6, y, accent, center, label);
    line(cob - 15, y - 2, cob - 11, y + 2, accent, 1.f, 1.4f);
    line(cob - 11, y + 2, cob - 7, y - 2, accent, 1.f, 1.4f);
    text(profile - cob > 74 ? L"挂单 COB" : L"COB", (cob + profile) * .5f, y, ink, center, label);
    text(L"成交 SVP", (profile + b.right) * .5f, y, ink, center, label);
    line(axis, b.top, axis, b.bottom, divider);
    line(cob, b.top, cob, p.bottom, divider);
    line(profile, b.top, profile, p.bottom, divider);
    line(axis, p.bottom, b.right, p.bottom, divider);
    if (f.v.showVolume) {
        line(cob, p.bottom, cob, b.bottom - timeline, divider);
        const float base = b.bottom - timeline;
        const float middle = (base + p.bottom) * .5f;
        const float a = cob + 12;
        Seq sells = 0, buys = 0, neutral = 0;
        for (const auto& bar : bars) {
            sells += bar.sells;
            buys += bar.buys;
            neutral += bar.neutral;
        }
        const float yBuy = middle - (neutral ? 18 : 10);
        const float ySell = middle + (neutral ? 0 : 10);
        text(L"主动买入", a, yBuy, green, left, label);
        text(L"主动卖出", a, ySell, red, left, label);
        text(std::to_wstring(buys), b.right - 10, yBuy, green, right);
        text(std::to_wstring(sells), b.right - 10, ySell, red, right);
        if (neutral) {
            text(L"中性成交", a, middle + 18, gray, left, label);
            text(std::to_wstring(neutral), b.right - 10, middle + 18, gray, right);
        }
        line(axis, base, b.right, base, divider);
    }
    text(dateText(m.timestamp_ms(f.last)) + L"   美东时间 · 股",
         (axis + b.right) * .5f, b.bottom - 12, dim, center, label);
}

void Chart::Impl::readout(const Frame& f) {
    const auto& v = f.v;
    const auto p = f.plot;
    const auto& m = f.market;
    const float y = f.bounds.top + header * .5f;
    const float x = p.left + 10;
    const bool hover = v.crosshair && v.mouseX >= p.left && v.mouseX < p.right &&
                       v.mouseY >= p.top && v.mouseY < p.bottom;
    const auto* dot = hover && v.showTrades && v.individual ? groups.selected() : nullptr;
    const auto* event = dot ? m.at(dot->first).execution(dot->tradeIndex) : nullptr;
    auto time = dot ? dot->first : hover ? static_cast<Seq>(std::floor(f.indexAt(v.mouseX))) :
                              f.last;
    const bool inHistory = time >= f.first && time <= f.last;
    int ns = hover && !dot && inHistory && m.at(time).detailed() ?
        std::clamp(int((f.indexAt(v.mouseX)-time)*1.e8), 0, m.at(time).throughNs-1) : 0;
    if (hover && !dot && inHistory && v.showHeat && v.heatIntervalMs) {
        const auto sample = f.heatSample(time, ns);
        time = sample.index;
        ns = sample.ns;
    }
    const auto tick = dot ? dot->price : static_cast<int>(std::round(f.priceAt(v.mouseY)));
    const auto price = priceText(tick, m);
    if (dot) {
        text(printTime(m.timestamp_ms(time), event), x, y, white);
        text(L"$" + price, x + 142, y, white);
        text(std::to_wstring(dot->total()) + L" 股", x + 225, y,
             dot->neutral ? gray : dot->buys ? green : red, left, label);
        if (event) {
            text(L"接收时", x + 308, y, dim, left, label);
            text(event->bid ? priceText(event->bid,m) : L"--", x+359, y, green);
            text(event->ask ? priceText(event->ask,m) : L"--", x+450, y, red);
        } else text(L"100 ms 时段 · 无逐笔时间", x + 308, y, dim, left, label);
    } else if (inHistory) {
        Column partial;
        const auto& col = hover ? m.at(time) : m.at(time).atEdge(f.stop()-time, partial);
        if (hover && col.detailed()) {
            const auto count = col.eventCount(ns);
            text(eventTime(col.timestamp_ms,ns), x,y,white);
            text(L"$" + price, x+142,y,white);
            text(L"挂单 " + std::to_wstring(std::lround(col.depthAt(tick,count))) + L" 股",x+224,y,ink,left,label);
            const int b = col.bidAt(count), a = col.askAt(count);
            text(b ? priceText(b,m) : L"--",x+359,y,green);
            text(a ? priceText(a,m) : L"--",x+450,y,red);
        } else if (hover) {
            text(clockText(m.timestamp_ms(time), true), x, y, white);
            text(L"价格", x + 100, y, dim, left, label);
            text(priceText(tick, m), x + 133, y, white);
            text(L"挂单", x + 207, y, dim, left, label);
            text(std::to_wstring(std::lround(col.depth(tick))), x + 240, y, white);
            Seq sells = 0, buys = 0, neutral = 0;
            for (const auto& t : col.trades)
                if (t.price == tick) (t.neutral ? neutral : t.buy ? buys : sells) += t.size;
            if (width(p) >= 464) {
                text(L"主买", x + 290, y, dim, left, label);
                text(std::to_wstring(buys), x + 323, y, green);
                text(L"主卖", x + 377, y, dim, left, label);
                text(std::to_wstring(sells), x + 410, y, red);
                if (neutral && width(p) >= 550) {
                    text(L"中性", x + 460, y, dim, left, label);
                    text(std::to_wstring(neutral), x + 493, y, gray);
                }
            }
        } else {
            const auto& frame = m.at(time);
            const int edge = std::clamp(int(std::llround((f.stop()-time)*1.e8))-1,0,frame.throughNs-1);
            text(frame.detailed() ? eventTime(frame.timestamp_ms,edge,3) : clockText(frame.timestamp_ms,true),x,y,white);
            text(L"买一", x + 100, y, dim, left, label);
            text(col.has_bid() ? priceText(col.bid, m) : L"--", x + 133, y, green);
            text(L"卖一", x + 207, y, dim, left, label);
            text(col.has_ask() ? priceText(col.ask, m) : L"--", x + 240, y, red);
            if (width(p) >= 464) {
                text(L"价差", x + 314, y, dim, left, label);
                text(col.has_bid() && col.has_ask() ? priceText(col.ask - col.bid, m) : L"--",
                     x + 347, y, ink);
            }
            if (width(p) >= 530) {
                const bool wide = width(p) >= 844;
                std::wstring status = !v.showTrades ? L"气泡已关闭" :
                    !tradeCount ? L"时段内无成交" : L"成交 " + std::to_wstring(tradeCount) + L" 笔";
                if (v.showTrades && clippedTrades) {
                    status = (wide ? status + L"   ·   " : L"") +
                             std::to_wstring(clippedTrades) + (wide ? L" 笔在视野外，按 A 适配" : L" 笔在轴外");
                } else if (v.showTrades && wide && neutralCount) {
                    status += L"   ·   中性 " + std::to_wstring(neutralCount) + L" 笔";
                }
                text(status, x + 415, y, v.showTrades && clippedTrades ? 0xffca72 : ink, left, label);
                if (width(p) >= 1000 && col.detailed() && !col.events.empty()) {
                    const auto& e = col.events.back();
                    const std::wstring kind = e.kind == 'L' ? L"盘口" : L"逐笔";
                    text(kind + L"  " + eventTime(col.timestamp_ms,e.offsetNs), x+690,y,0x8ed6ff,left,label);
                }
            }
        }
    } else {
        text(L"此处无行情", x, y, dim, left, label);
    }
    if (v.showHeat && width(p) > 687) {
        const auto threshold = std::to_wstring(v.heatThreshold(m.heat_scale()));
        const auto peak = std::to_wstring(std::lround(m.heat_scale()));
        text(L"挂单色标", p.right - 114, y, dim, right, label);
        text(threshold + L" - " + peak + L"+", p.right - 10, y, ink, right);
    }
    if (!hover) return;
    const float base = f.bounds.bottom - timeline;
    const float hx = dot ? f.x(*dot) : v.mouseX;
    const float hy = dot ? f.y(dot->tick()) : v.mouseY;
    line(hx, p.top, hx, base, white, .77f, 1, dashed.Get());
    line(p.left, hy, p.right, hy, white, .77f, 1, dashed.Get());
    const auto half = static_cast<float>(v.row * .5);
    fill({p.right + priceWidth, std::max(p.top, f.y(tick) - half),
          f.bounds.right, std::min(p.bottom, f.y(tick) + half)}, white, .15f);
    const float tagY = std::clamp(hy, p.top + 9, p.bottom - 9);
    fill({p.right, tagY - 9, p.right + priceWidth, tagY + 9}, 0xcbe7ff);
    text(price, p.right + priceWidth * .5f, tagY, background, center, price.size() > 8 ? compact : normal);
    if (inHistory) {
        const bool precise = m.at(time).detailed();
        const float pad = precise ? 72.f : 48.f;
        const float tagX = std::clamp(hx, p.left + pad, p.right - pad);
        fill({tagX - pad, base + 2, tagX + pad, base + 22}, 0xcbe7ff);
        text(precise && !dot ? eventTime(m.timestamp_ms(time),ns) : printTime(m.timestamp_ms(time),event),
             tagX, base + 12, background, center);
    }
    if (dot) printTooltip(f, *dot);
    else if (v.showTrades && groups.selected()) tooltip(f);
    else if (v.showHeat && inHistory) depthTooltip(f, time, ns, tick);
}

void Chart::Impl::depthTooltip(const Frame& f, Seq time, int ns, int tick) {
    const auto p = f.plot;
    constexpr float w = 320, gap = 17, row = 18;
    const float mx = f.v.mouseX, my = f.v.mouseY;
    // If neither side can fit the panel, shorten it to stay entirely above
    // or below the crosshair, even at the minimum window size.
    const bool beside = std::max(mx-p.left, p.right-mx) >= w + gap + 4;
    const float room = beside ? height(p)-8 : std::max(my-p.top, p.bottom-my)-gap-4;
    if (width(p) < w + 8 || room < 56) return;
    const auto& m = f.market;
    const auto history = depthHistory(m, time, ns, tick);
    const auto& points = history.changes;
    // Keep empty space clear. A level that just disappeared still has history.
    if (!history.current && points.empty()) return;

    const bool graph = !points.empty() && history.spanNs && room >= 154;
    const float table = graph ? 90.f : 32.f;
    const int rows = std::min({5, static_cast<int>(points.size()),
                               static_cast<int>((room - table - 31) / row)});
    const float h = rows > 0 ? table + 31 + rows * row : 56;
    const float x = std::clamp(mx + gap + w > p.right - 4 ? mx - gap - w : mx + gap,
                               p.left + 4, p.right - w - 4);
    const float y = std::clamp(my + gap + h > p.bottom - 4 ? my - gap - h : my + gap,
                               p.top + 4, p.bottom - h - 4);
    const float start = x + 12, end = x + w - 12;
    const auto changeColor = [](int d) { return d > 0 ? green : d < 0 ? red : dim; };
    const auto signedSize = [](int d) { return (d > 0 ? L"+" : L"") + std::to_wstring(d); };
    const auto age = history.spanNs;
    wchar_t duration[32];
    if (age >= 1'000'000'000) swprintf_s(duration, L"%.1f 秒", age / 1.e9);
    else if (age >= 1'000'000) swprintf_s(duration, L"%.1f 毫秒", age / 1.e6);
    else if (age >= 1'000) swprintf_s(duration, L"%.1f 微秒", age / 1.e3);
    else swprintf_s(duration, L"%lld 纳秒", age);

    constexpr Color blue = 0x74caff;
    fill({x-1,y-1,x+w+1,y+h+1}, 0x40586d);
    fill({x,y,x+w,y+h}, 0x0c1725, .99f);
    fill({x,y,x+2,y+h}, blue);
    text(L"挂单变化", start, y+16, ink, left, label);
    text(L"$" + priceText(tick,m), x+73, y+16, white);
    const std::wstring side = !history.current ? L"此时" : history.buy ? L"买盘" : L"卖盘";
    text(side + L"  " + std::to_wstring(history.current) + L" 股", end, y+16,
         !history.current ? ink : history.buy ? green : red, right, label);
    if (rows <= 0) {
        if (points.empty())
            text(age ? std::wstring(duration) + L"内挂单量未变" : L"当前为首个可用盘口",
                 start, y+39, dim, left, label);
        else {
            const auto& last = points.front();
            text(L"最近变化", start, y+39, dim, left, label);
            text(std::to_wstring(last.before) + L" → " + std::to_wstring(last.after), x+235, y+39, ink, right);
            text(signedSize(last.after-last.before), end, y+39, changeColor(last.after-last.before), right);
        }
        return;
    }
    const bool precise = m.at(time).detailed();
    if (graph) {
        int low = history.current, high = low;
        for (const auto& point : points) {
            low = std::min(low, point.before);
            high = std::max(high, point.before);
        }
        const auto level = [&](int size) { return y+61 - 27.f*(size-low)/(high-low); };
        fill({start,y+30,end,y+65}, 0x132436);
        float lastX = end;
        // Work back from the cursor, preserving time spent at each size.
        const auto step = [&](float at, int size) {
            const float top = level(size);
            fill({at,top,lastX,y+65},blue,.14f);
            line(at,top,lastX,top,blue,1,1.5f);
            lastX = at;
        };
        for (const auto& point : points) {
            const float at = end - (end-start)*static_cast<float>(double(point.ageNs)/age);
            step(at, point.after);
            line(at,level(point.before),at,level(point.after),blue,1,1.5f);
        }
        step(start, points.back().before);
        rt->FillEllipse({{end,level(history.current)},2.5f,2.5f},color(white));
        const int net = history.current - points.back().before;
        text(std::wstring(duration) + L"前", start, y+77, dim, left, label);
        text(L"净变化  " + signedSize(net), x+w*.5f, y+77, changeColor(net), center, label);
        text(precise ? eventTime(m.timestamp_ms(time),ns,3) : clockText(m.timestamp_ms(time),true),
             end, y+77, ink, right);
    }
    const float top = y + table;
    line(start,top,end,top,divider);
    text(L"美东时间 ↓", start, top+12, dim, left, label);
    text(L"挂单量（股）", x+177, top+12, dim, center, label);
    text(L"增减", end, top+12, dim, right, label);
    // Milliseconds are easier to scan. Keep all nine digits when multiple
    // changes would otherwise share the same displayed time.
    bool fine = false;
    for (int j = 1; j < rows; ++j)
        if (points[j].frame == points[j-1].frame &&
            points[j].offsetNs / 1000000 == points[j-1].offsetNs / 1000000) fine = true;
    for (int j = 0; j < rows; ++j) {
        const auto& point = points[j];
        const float cy = top + 32 + j*row;
        const int delta = point.after - point.before;
        const auto ms = m.timestamp_ms(point.frame);
        text(precise ? eventTime(ms,point.offsetNs,fine ? 9 : 3) : clockText(ms,true),
             start, cy, ink, left, fine ? compact : normal);
        text(std::to_wstring(point.before), x+164, cy, ink, right, fine ? compact : normal);
        text(L"→", x+177, cy, dim, center, label);
        text(std::to_wstring(point.after), x+190, cy, white);
        text(signedSize(delta), end, cy, changeColor(delta), right, std::abs(delta) >= 10000000 ? compact : normal);
    }
}

void Chart::Impl::printTooltip(const Frame& f, const bubbles::Bubble& dot) {
    const auto& m = f.market;
    const auto& col = m.at(dot.first);
    const auto* event = col.execution(dot.tradeIndex);
    const float x0 = f.x(dot), y0 = f.y(dot.tick()), gap = dot.radius + 14;
    const auto p = f.plot;
    const float w = 258, h = event ? 168.f : 117.f;
    if (height(p) < h + 6) return;
    const float x = std::clamp(x0 + gap + w > p.right ? x0 - gap - w : x0 + gap, p.left + 3, p.right - w - 3);
    const float y = std::clamp(y0 - h * .5f, p.top + 3, p.bottom - h - 3);
    const float end = x + w - 12;
    const auto accent = dot.neutral ? gray : dot.buys ? green : red;
    rt->PushAxisAlignedClip(p, D2D1_ANTIALIAS_MODE_ALIASED);
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    ball(dot, x0, y0, f.v.dots3D);
    rt->DrawEllipse(D2D1::Ellipse({x0, y0}, dot.radius + 1.5f, dot.radius + 1.5f), color(white));
    fill({x,y,x+w,y+h}, background, .98f);
    fill({x,y,x+2,y+h}, accent);
    text(L"$" + priceText(dot.price, m), x+12, y+16, white);
    const auto side = dot.neutral ? L"方向未知" : dot.buys ? L"主动买入" : L"主动卖出";
    text(std::to_wstring(dot.total()) + L" 股   " + side, end, y+16, accent, right, label);
    text(printTime(col.timestamp_ms, event), x+12, y+37, ink);
    const auto quotes = [&](float dy, const wchar_t* title, const std::wstring& bid, const std::wstring& ask) {
        text(title, x+12, y+dy, dim, left, label);
        text(bid, x+155, y+dy, green, right);
        text(ask, end, y+dy, red, right);
    };
    if (event) {
        text(L"本机接收 · 美东",end,y+37,dim,right,label);
        text(L"源时间 UTC",x+12,y+62,dim,left,label);
        text(event->sourceMs > 0 ? eventTime(event->sourceMs,0,3) : L"--",end,y+62,ink,right);
        quotes(83, L"接收时盘口",
               event->bid ? priceText(event->bid,m) : L"--",event->ask ? priceText(event->ask,m) : L"--");
        text(L"富途逐笔序号",x+12,y+108,dim,left,label);
        text(event->sequence ? std::to_wstring(event->sequence) : L"--",end,y+108,ink,right);
        text(L"按推送先后排列，源时间仅供核对",x+12,y+127,dim,left,label);
    } else {
        text(L"仅有 100 ms 时段", end, y+37, dim, right, label);
        quotes(65, L"帧末买卖一", col.has_bid() ? priceText(col.bid,m) : L"--",
               col.has_ask() ? priceText(col.ask,m) : L"--");
    }
    line(x+12, y+h-31, end, y+h-31, divider);
    text(L"第 " + std::to_wstring(groups.selection()+1) + L" / " + std::to_wstring(groups.hits.size()) +
         L" 笔", x+12, y+h-16, ink, left, label);
    text(groups.hits.size() > 1 ? L"Tab 切换   V 合并" : L"V 合并", end, y+h-16, 0x8ccaff, right, label);
    rt->PopAxisAlignedClip();
}

void Chart::Impl::tooltip(const Frame& f) {
    const auto& dot = *groups.selected();
    const auto& m = f.market;
    const auto p = f.plot;
    const auto total = groups.hits.size();
    const auto extra = std::min<std::size_t>(dot.neutral ? 2 : 3, total - 1);
    const float x0 = f.x(dot), y0 = f.y(dot.price), gap = dot.radius + 14;
    constexpr float w = 216;
    const float shift = dot.neutral ? 20.f : 0.f;
    const float h = 119.f + shift + (extra ? 24.f + 18.f * static_cast<float>(extra) : 0);
    if (height(p) < h + 6) return;
    const float x = std::clamp(x0 + gap + w > p.right ? x0 - gap - w : x0 + gap,
                               p.left + 3, p.right - w - 3);
    const float y = std::clamp(y0 - h * .5f, p.top + 3, p.bottom - h - 3);
    const float end = x + w - 11;
    const auto c = dot.neutral >= std::max(dot.buys, dot.sells) ? gray :
                   dot.buys == dot.sells ? white : dot.buys > dot.sells ? green : red;
    rt->PushAxisAlignedClip(p, D2D1_ANTIALIAS_MODE_ALIASED);
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    ball(dot, x0, y0, f.v.dots3D);
    rt->DrawEllipse(D2D1::Ellipse({x0, y0}, dot.radius + 1.5f, dot.radius + 1.5f),
                    color(white), 1);
    fill({x, y, x + w, y + h}, background, .97f);
    fill({x, y, x + 2, y + h}, c);
    text(L"$" + priceText(dot.price, m), x + 11, y + 14, white);
    text(std::to_wstring(dot.total()) + L" 股  ·  " +
         std::to_wstring(dot.buyCount + dot.sellCount + dot.neutralCount) + L" 笔", end, y + 14, white, right, label);
    auto time = clockText(m.timestamp_ms(dot.first), true);
    if (dot.last != dot.first) time += L" - " + clockText(m.timestamp_ms(dot.last), true);
    text(time, x + 11, y + 34, dim);
    const auto side = [&](bool buy, float lineY) {
        const auto color = buy ? green : red;
        text(buy ? L"主动买入" : L"主动卖出", x + 11, lineY, color, left, label);
        text(std::to_wstring(buy ? dot.buys : dot.sells) + L" 股", x + 145, lineY, color, right, label);
        text(std::to_wstring(buy ? dot.buyCount : dot.sellCount) + L" 笔", end, lineY, ink, right, label);
    };
    side(true, y + 57);
    side(false, y + 78);
    if (dot.neutral) {
        text(L"中性成交", x + 11, y + 98, gray, left, label);
        text(std::to_wstring(dot.neutral) + L" 股", x + 145, y + 98, gray, right, label);
        text(std::to_wstring(dot.neutralCount) + L" 笔", end, y + 98, ink, right, label);
    }
    const float lower = y + shift;
    const auto depth = std::lround(m.at(dot.last).depth(dot.price));
    text(L"帧末挂单  ·  V 逐笔", x + 11, lower + 101, dim, left, label);
    text(std::to_wstring(depth) + L" 股", end, lower + 101, ink, right, label);
    if (extra) {
        line(x + 11, lower + 115, end, lower + 115, divider);
        const auto index = static_cast<std::size_t>(groups.selection());
        text(L"重叠 " + std::to_wstring(index + 1) + L"/" + std::to_wstring(total),
             x + 11, lower + 128, white, left, label);
        text(L"Tab 切换", end, lower + 128, 0x8ccaff, right, label);
        for (std::size_t i = 1; i <= extra; ++i) {
            const auto& other = groups.dots[groups.hits[(index + i) % total]];
            const float row = lower + 128 + static_cast<float>(i) * 18;
            text(L"$" + priceText(other.price, m), x + 11, row, ink);
            if (other.neutral) {
                text(L"共 " + std::to_wstring(other.total()) + L"  中性 " + std::to_wstring(other.neutral),
                     end, row, gray, right, label);
            } else {
                text(L"买 " + std::to_wstring(other.buys), x + 138, row, green, right, label);
                text(L"卖 " + std::to_wstring(other.sells), end, row, red, right, label);
            }
        }
    }
    rt->PopAxisAlignedClip();
}

Chart::Chart() = default;
Chart::~Chart() = default;
int Chart::hoverCount() const { return impl_ ? static_cast<int>(impl_->groups.hits.size()) : 0; }
double Chart::hoverTime() const {
    return hoverCount() ? impl_->groups.selected()->center : -1.;
}
void Chart::reset() { impl_.reset(); }
unsigned Chart::heatColor(float level) { return ramp(std::clamp(level, 0.f, 1.f)); }
long View::heatThreshold(float scale) const {
    return std::lround(scale * std::clamp(heatFloor, 0.f, .8f));
}

Rect Chart::plot(Rect bounds, const View& view) {
    const float side = priceWidth + std::clamp(std::round(width(bounds) * .165f), 140.f, 252.f);
    const float bars = view.showVolume ? std::clamp(std::round(height(bounds) * .135f), 59.f, 140.f) : 0;
    return {bounds.left, bounds.top + header, bounds.right - side, bounds.bottom - timeline - bars};
}

void Chart::draw(ID2D1RenderTarget* target, IDWriteFactory* write, Rect bounds,
                 const Market& market, const View& view) {
    if (!target || !write || view.step <= 0 || view.row <= 0) return;
    if (!impl_ || impl_->rt != target || impl_->write != write) {
        impl_ = std::make_unique<Impl>();
        if (!impl_->init(target, write)) { reset(); return; }
    }
    auto& g = *impl_;
    const Frame frame(bounds, market, view);
    g.groups.hits.clear();
    const Rect p = frame.plot;
    g.fill(bounds, panel);
    if (width(p) < 312 || height(p) < 24 || frame.last < frame.first) return;
    const auto aa = target->GetAntialiasMode();
    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    g.fill({p.left, p.top, p.right, bounds.bottom - timeline}, background);
    target->PushAxisAlignedClip(p, D2D1_ANTIALIAS_MODE_ALIASED);
    if (view.showHeat) g.heat.draw(target, frame);
    target->PopAxisAlignedClip();
    g.grid(frame);
    target->PushAxisAlignedClip(p, D2D1_ANTIALIAS_MODE_ALIASED);
    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (view.showQuotes) {
        g.quotes(frame, true);
        g.quotes(frame, false);
    }
    if (view.showTrades || view.showVolume) g.trades(frame);
    target->PopAxisAlignedClip();
    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    if (view.showVolume) g.volume(frame);
    g.ladder(frame);
    g.line(bounds.left, p.top, bounds.right, p.top, divider);
    g.readout(frame);
    target->SetAntialiasMode(aa);
}

} // namespace bm
