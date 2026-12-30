#include "chart.hpp"
#include "market.hpp"
#include "workspace.hpp"

#include <wincodec.h>
#include <wrl/client.h>

#include <iostream>
#include <stdexcept>

namespace {
using Microsoft::WRL::ComPtr;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Apartment {
    Apartment() { check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM"); }
    ~Apartment() { CoUninitialize(); }
};

unsigned readPixel(IWICBitmap* pixels, int x, int y) {
    const WICRect rect{x, y, 1, 1};
    unsigned color = 0;
    check(SUCCEEDED(pixels->CopyPixels(&rect, 4, 4, reinterpret_cast<BYTE*>(&color))), "Read pixel");
    return color & 0xffffffu;
}

void liveHistory(ID2D1RenderTarget* target, IDWriteFactory* write, IWICBitmap* pixels) {
    constexpr int frames = 30 * 60 * 1000 / bm::Market::interval_ms;
    bm::Workspace app;
    auto& v = app.view;
    v.showQuotes = v.showVolume = v.showTrades = false;
    app.layout.update(target->GetSize(), v);
    bm::Column c;
    c.eventSource = bm::EventSource::Futu;
    c.openBid = c.bid = 10000;
    c.bids = {10, 4400};
    for (int i = 0; i < frames; ++i) {
        // The wall moves down one tick exactly halfway through the session.
        if (i == frames / 2) {
            c.bids = {10, 0, 4400};
            c.events = {{0, 0, c.bid, 0, -1, 2, 'L', 0}};
            c.changes = {{c.bid - 1, 4400, 0, true}, {c.bid - 2, 0, 4400, true}};
        }
        app.market.append(c);
        c.events.clear();
        c.changes.clear();
    }
    app.latest(true);
    const auto plot = app.layout.plot;
    const float y = (plot.top + plot.bottom) * .5f;
    bm::Chart chart;
    const auto draw = [&] {
        app.prepareView();
        target->BeginDraw();
        chart.draw(target, write, app.layout.bounds, app.market, v);
        check(SUCCEEDED(target->EndDraw()), "Draw live history");
    };
    const auto wall = [&](int frame, int level) {
        const int x = int(plot.right + (frame - v.right - 1) * v.step);
        check(x >= plot.left && x < plot.right, "Live sample outside visible time range");
        const int row = int(y + (v.center - c.bid + level) * v.row) + 2;
        return (readPixel(pixels, x, row) >> 16) > 180;
    };
    app.zoom(plot.right, y, .0001, false);
    draw();
    check(app.market.first() == 0 && frames * v.step <= app.width() + 1.e-6,
          "Cannot fit 30 minutes of live data");
    constexpr int early = frames / 4, late = 3 * frames / 4;
    check(wall(early, 1) && !wall(early, 2) && !wall(late, 1) && wall(late, 2),
          "Early and late order books did not render at their own times");

    // Zoom to the last 15 minutes, then drag almost one screen back.
    app.zoom(plot.right, y, 2 * app.width() / (frames * v.step), false);
    draw();
    check(wall(late, 2) && !wall(late, 1), "Wrong book after zooming into recent data");
    app.press(plot.left + 8, y);
    app.move(plot.right - 8, y);
    draw();
    check(!app.follow && wall(early, 1) && !wall(early, 2), "Early book lost after dragging back");
}

void run(bool events) {
    constexpr UINT w = 720, h = 280;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> write;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> pixels;
    ComPtr<ID2D1RenderTarget> target;
    check(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf())), "D2D");
    check(SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                    reinterpret_cast<IUnknown**>(write.GetAddressOf()))), "DWrite");
    check(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(wic.GetAddressOf()))), "WIC");
    check(SUCCEEDED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad,
                                     &pixels)), "CreateBitmap");
    const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    check(SUCCEEDED(d2d->CreateWicBitmapRenderTarget(pixels.Get(), props, &target)), "WIC target");

    bm::Column col;
    col.timestamp_ms = 0;
    col.bid = 10003;
    col.bids = {1, 17, 43, 100, 2000, 4400, 99, 0};
    if (events) {
        col.eventSource = bm::EventSource::Nasdaq;
        col.openBid = 10002;
        col.events = {{50000000, 1, col.bid, 0, -1, 1, 'A', 0}};
        col.changes = {{col.bid, 0, 1, true}};
    }
    bm::Market market;
    market.append(col);
    bm::Chart chart;
    bm::View v;
    v.showQuotes = v.showVolume = v.showTrades = false;
    v.center = 10000;
    v.step = 40;
    v.row = 16;
    const auto bounds = D2D1::RectF(0, 0, w, h);
    const auto plot = bm::Chart::plot(bounds, v);
    // Sample inside each price band, clear of grid lines. The last 40 pixels
    // span the only frame. In event mode the 1-share order joins halfway in.
    const auto pixel = [&](int level, int fromRight = 10) {
        const int y = int((plot.top + plot.bottom) * .5 + (level - 3) * v.row) + 3;
        return readPixel(pixels.Get(), int(plot.right) - fromRight, y);
    };
    const auto draw = [&](float scale, float floor = 0.f) {
        market.set_heat_scale(scale);
        v.heatFloor = floor;
        target->BeginDraw();
        chart.draw(target.Get(), write.Get(), bounds, market, v);
        check(SUCCEEDED(target->EndDraw()), "Draw heatmap");
        check(pixel(7) == pixel(7, 60), "Empty price level is colored");
    };
    draw(4400);
    const auto empty = pixel(7), one = pixel(0), wall = pixel(5);
    check(one != empty && pixel(1) != empty && pixel(3) != empty, "1, 17 or 100 shares disappeared");
    check(pixel(0, 30) == (events ? empty : one), "Wrong intraframe heat timing");
    check(pixel(4) != empty && pixel(4) != pixel(3) && pixel(4) != wall &&
          (wall >> 16) > 180 && (wall & 255) < 128, "2000 and 4400 share walls lost contrast");
    draw(4400, 100.f / 4400.f);
    check(pixel(6) == empty && pixel(3) != empty, "Threshold must hide 99 shares and retain 100");
    draw(4400);
    check(pixel(0) == one, "Stale filter in heat cache");
    draw(12000);
    check(pixel(2) != empty && pixel(5) != wall, "43 shares disappeared or scale change ignored");
    draw(4400);
    check(pixel(5) == wall, "Stale scale in heat cache");
    if (events) liveHistory(target.Get(), write.Get(), pixels.Get());
}
} // namespace

int main() {
    try {
        const Apartment apartment;
        run(false);
        run(true);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
