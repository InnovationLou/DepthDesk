#include "test_market.hpp"
#include "workspace.hpp"

#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <numbers>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
constexpr int warmup = 24;
constexpr int frames = 180;

void check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) {
        std::cerr << operation << " HRESULT 0x" << std::hex << static_cast<unsigned>(hr) << '\n';
        throw std::runtime_error("Direct2D benchmark failed");
    }
}

struct Apartment {
    Apartment() { check(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED), "CoInitializeEx"); }
    ~Apartment() { CoUninitialize(); }
};

struct Surface {
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> write;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> pixels;
    ComPtr<ID2D1RenderTarget> target;
    bm::Chart chart;

    Surface(UINT width, UINT height) {
        check(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf()), "D2D");
        check(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                  reinterpret_cast<IUnknown**>(write.GetAddressOf())), "DWrite");
        check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                               IID_PPV_ARGS(wic.GetAddressOf())), "WIC");
        check(wic->CreateBitmap(width, height, GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapCacheOnLoad, &pixels), "CreateBitmap");
        const auto properties = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        check(d2d->CreateWicBitmapRenderTarget(pixels.Get(), properties, &target), "WIC target");
    }

    HRESULT draw(const bm::Workspace& scene) {
        target->BeginDraw();
        target->Clear(D2D1::ColorF(0x091421));
        chart.draw(target.Get(), write.Get(), scene.layout.bounds, scene.market, scene.view);
        return target->EndDraw();
    }

    // Guard against measuring a no-op renderer. Outside the timed section.
    void verify(D2D1_RECT_F plot) const {
        const WICRect rect{static_cast<int>((plot.right + plot.left) / 2),
                           static_cast<int>(plot.top), 1, static_cast<int>(plot.bottom - plot.top)};
        std::vector<std::uint32_t> stripe(rect.Height);
        check(pixels->CopyPixels(&rect, 4, static_cast<UINT>(stripe.size() * 4),
                                 reinterpret_cast<BYTE*>(stripe.data())), "CopyPixels");
        std::sort(stripe.begin(), stripe.end());
        if (std::unique(stripe.begin(), stripe.end()) - stripe.begin() < 4)
            throw std::runtime_error("Unexpected blank plot");
    }
};

enum class Action { Crosshair, Pan, Zoom };

int run(Surface& surface, Action action, const char* name) {
    bm::Workspace scene;
    scene.market = bm::test::TestMarket{};
    scene.latest(true);
    scene.layout.update(surface.target->GetSize(), scene.view);
    const auto plot = scene.layout.plot;
    const float width = plot.right - plot.left;
    const float height = plot.bottom - plot.top;
    const float x = plot.left + width * 0.22f;
    const float y = plot.top + height * 0.5f;
    const float anchor = plot.left + width * .58f;
    const double originalStep = scene.view.step;
    if (action == Action::Pan) scene.press(x, y);
    if (action == Action::Zoom) scene.move(anchor, y);

    // Freeze the input book. Drive the same interaction code as the window,
    // but measure just the chart draw call and completion on the WIC target.
    std::vector<double> samples;
    samples.reserve(frames);
    int failures = 0;
    for (int i = -warmup; i < frames; ++i) {
        const double phase = 2 * std::numbers::pi * i / frames;
        const auto fraction = static_cast<float>(.5 - .5 * std::cos(phase));
        switch (action) {
        case Action::Crosshair:
            scene.move(x + width * .6f * fraction, y + height * .22f * static_cast<float>(std::sin(phase)));
            break;
        case Action::Pan:
            scene.move(x + width * .42f * fraction, y);
            break;
        case Action::Zoom:
            scene.zoom(anchor, y, originalStep * (1. + 1.5 * fraction) / scene.view.step, false);
            break;
        }
        const auto start = Clock::now();
        const HRESULT hr = surface.draw(scene);
        const auto end = Clock::now();
        if (i < 0) {
            check(hr, "Warmup draw");
            if (i == -1) surface.verify(plot);
        } else if (FAILED(hr)) {
            ++failures;
        } else {
            samples.push_back(std::chrono::duration<double, std::milli>(end - start).count());
        }
    }
    std::cout << name << " frames=" << frames << " fail=" << failures;
    if (!samples.empty()) {
        std::sort(samples.begin(), samples.end());
        const auto n = samples.size();
        std::cout << " median=" << (samples[(n - 1) / 2] + samples[n / 2]) * .5
                  << " p95=" << samples[(95 * n - 1) / 100] << " max=" << samples.back() << " ms";
    }
    std::cout << std::endl;
    return failures;
}
} // namespace

int main(int argc, char** argv) {
    const bool qhd = argc == 2 && std::string_view(argv[1]) == "--qhd";
    if (argc != 1 && !qhd) {
        std::cerr << "Usage: chart_bench [--qhd]\n";
        return 2;
    }
    try {
        const Apartment apartment;
        const UINT width = qhd ? 2560 : 1440;
        const UINT height = qhd ? 1440 : 860;
        Surface surface(width, height);
        std::cout << std::fixed << std::setprecision(3) << width << 'x' << height
                  << " Direct2D/WIC software chart, warmup=" << warmup
                  << ", wall time per draw; no GPU or display presentation\n";
        int failures = run(surface, Action::Crosshair, "crosshair");
        failures += run(surface, Action::Pan, "pan");
        failures += run(surface, Action::Zoom, "anchor_zoom");
        return failures == 0 ? 0 : 1;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
