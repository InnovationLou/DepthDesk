#include "window.hpp"
#include <shellapi.h>
#include <wincodec.h>

namespace bm::shell {
static HRESULT savePng(IWICImagingFactory* wic, IWICBitmap* bitmap, const wchar_t* path) {
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    UINT w = 0, h = 0;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    HRESULT hr = bitmap->GetSize(&w, &h);
    if (SUCCEEDED(hr)) hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path, GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
    if (SUCCEEDED(hr)) hr = frame->WriteSource(bitmap, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    return hr;
}

// Exercise the same rendering path without showing or focusing a window.
HRESULT App::offScreen(const wchar_t* path, int x, int y, int cycle) {
    auto& app = tabs.active();
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> target;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&wic));
    if (SUCCEEDED(hr))
        hr = wic->CreateBitmap(previewWidth, previewHeight, GUID_WICPixelFormat32bppPBGRA,
                               WICBitmapCacheOnLoad, &bmp);
    if (SUCCEEDED(hr))
        hr = factory->CreateWicBitmapRenderTarget(bmp.Get(), D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
            D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96), &target);
    if (FAILED(hr)) return hr;
    auto frame = [&]() { return render(target.Get()); };
    // Only --smoke-test exercises chart gestures on a fixed in-memory book.
    // It has no live connection, recording, displayed window or output file.
    auto addTestColumn = [&]() {
        Column c;
        c.bid = 10000;
        c.ask = 10001;
        c.bids.front() = c.asks.front() = 100;
        c.timestamp_ms = (app.market.last() + 1) * Market::interval_ms;
        app.market.append(c);
    };
    if (!path) {
        for (int i = 0; i < 2400; ++i) addTestColumn();
        app.latest(true);
    }
    if (x >= 0) {
        app.layout.update(target->GetSize(), app.view, app.source == Source::Futu);
        app.move(static_cast<float>(x), static_cast<float>(y));
    }
    if (FAILED(hr = frame())) return hr;
    if (path) {
        if (cycle != 0) {
            if (chart.hoverCount() < 2) return E_INVALIDARG;
            app.cycleHover(chart.hoverCount(), cycle);
            if (FAILED(hr = frame())) return hr;
        }
        return savePng(wic.Get(), bmp.Get(), path);
    }

    auto& v = app.view;
    auto stepTest = [&] {
        addTestColumn();
        app.onData();
    };
    const auto pausedAt = app.market.last();
    app.action(Pause);
    stepTest();
    const auto last = app.market.last();
    if (last != pausedAt + 1 || v.right != static_cast<double>(pausedAt)) return E_FAIL;
    const double step = v.step;
    const float right = app.layout.plot.right;
    const double anchor = v.right - (right - 500) / v.step;
    app.zoom(500, 300, 2, false);
    app.move(500, 300);
    if (v.step <= step || !v.crosshair || app.follow ||
        std::abs(v.right - (right - 500) / v.step - anchor) > 1e-6) return E_FAIL;
    if (FAILED(hr = frame())) return hr;
    const auto before = v;
    app.press(500, 300);
    app.move(600, 320);
    if (v.right >= before.right || v.center <= before.center) return E_FAIL;
    if (FAILED(hr = frame())) return hr;
    app.drag = Drag::None;
    app.press(right + 10, 300);
    app.move(right + 10, 250);
    if (v.row <= before.row) return E_FAIL;
    if (FAILED(hr = frame())) return hr;
    app.drag = Drag::None;
    app.press(500, app.layout.bounds.bottom - 10);
    app.move(450, app.layout.bounds.bottom - 10);
    app.move(410, app.layout.bounds.bottom - 10);
    const auto newStep = v.step;
    if (newStep <= before.step) return E_FAIL;
    app.drag = Drag::None;
    app.restoreZoom(false);
    if (v.step != before.step) return E_FAIL;
    app.restoreZoom(true);
    if (v.step != newStep) return E_FAIL;
    app.pan(-10);
    const auto bubble = app.layout.buttons[Bubbles];
    app.press(bubble.right - 1, bubble.bottom - 5);
    if (v.dotScale != 2) return E_FAIL;
    app.drag = Drag::None;
    app.press(app.layout.buttons[Filter].left + 50, 20);
    if (v.heatFloor <= 0) return E_FAIL;
    app.drag = Drag::None;
    app.action(Volume);
    if (FAILED(hr = frame())) return hr;
    app.action(Pause);
    app.action(Latest);
    stepTest();
    if (app.market.last() != last + 1 || v.right != static_cast<double>(last + 1)) return E_FAIL;
    app.move(450, 300);
    app.cycleHover(1, 1);
    if (app.inspecting) return E_FAIL;
    app.cycleHover(3, -1);
    if (!app.inspecting || v.hoverCycle != 2) return E_FAIL;
    stepTest();
    if (v.right != static_cast<double>(last + 1) || app.market.last() != last + 2) return E_FAIL;
    app.cycleHover(3, 1);
    if (!app.inspecting || v.hoverCycle != 0) return E_FAIL;
    app.move(-1, -1);
    if (app.inspecting || v.crosshair || v.right != static_cast<double>(last + 2)) return E_FAIL;
    // 800 DIPs at 180% DPI uses stacked sliders and hides the +/- buttons.
    target->SetDpi(172.8f, 172.8f);
    app.action(Volume);
    if (FAILED(hr = frame())) return hr;
    if (!app.layout.compact || app.layout.buttons[ZoomIn].right > 0) return E_FAIL;
    const auto& buttons = app.layout.buttons;
    for (int id = 1; id < ActionCount; ++id) {
        const auto b = buttons[id];
        if (b.right <= b.left) continue;
        if (app.layout.hit((b.left + b.right) / 2, (b.top + b.bottom) / 2) != id)
            return E_FAIL;
        for (int n = 1; n < id; ++n) {
            const auto a = buttons[n];
            if (a.right > b.left && a.left < b.right && a.top < b.bottom && a.bottom > b.top)
                return E_FAIL;
        }
    }
    const auto style = buttons[DotStyle];
    if (!v.dots3D) return E_FAIL;
    app.press(style.left + 3, style.top + 3);
    if (v.dots3D || !v.showTrades) return E_FAIL;
    if (FAILED(hr = frame())) return hr;
    app.action(DotStyle);
    if (!v.dots3D) return E_FAIL;
    app.press(buttons[Filter].left, buttons[Filter].top + 2);
    if (v.heatFloor != 0) return E_FAIL;
    app.drag = Drag::None;
    app.press(buttons[Bubbles].left, buttons[Bubbles].top + 2);
    if (v.dotScale != .5f) return E_FAIL;
    app.drag = Drag::None;
    releaseTarget();
    if (FAILED(hr = frame())) return hr;
    target->SetDpi(96, 96);
    return smokePanels(target.Get());
}

HRESULT App::smokePanels(ID2D1RenderTarget* target) {
    auto cancel = [&] {
        dialogs.handle(nullptr, WM_KEYDOWN, VK_ESCAPE, 0, 96);
        processResult(nullptr);
        return !dialogs.active();
    };
    tabs.active().market = Market{};
    tabs.active().latest(true);
    panel(DialogKind::Search);
    if (tabs.count() || dialogs.kind() != DialogKind::Search || !cancel()) return E_FAIL;
    if (FAILED(render(target))) return E_FAIL;
    const auto b = tabs.active().layout.bounds;
    if (!clickStrip(b.right/2, (b.top + b.bottom)/2 + 50) ||
        dialogs.kind() != DialogKind::Search || FAILED(render(target)) || !cancel()) return E_FAIL;
    if (!clickStrip(b.right-50, Layout::tabTop+18) ||
        dialogs.kind() != DialogKind::Folders || FAILED(render(target)) || !cancel()) return E_FAIL;
    panel(DialogKind::Record);
    if (dialogs.kind() != DialogKind::Record || FAILED(render(target)) || !cancel() ||
        tabs.anyRecording()) return E_FAIL;
    command(OpenFileAction);
    if (dialogs.kind() != DialogKind::Replay || FAILED(render(target)) || !cancel()) return E_FAIL;
    return render(target);
}

int start(HINSTANCE instance, int show, int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--session-test")
        return Session::selfTest() ? Dialogs::selfTest() : 8;
    if (argc == 2 && std::wstring_view(argv[1]) == L"--symbol-test")
        return Dialogs::liveTest();

    Options cli;
    if (!cli.parse(argc, argv)) return 7;
    App desktop(cli);
    if (FAILED(desktop.init())) return 4;
    if (cli.persist) desktop.tabs.restore();
    if (cli.offline()) desktop.setupDialogs(nullptr);
    for (const auto& file : cli.replay) {
        desktop.tabs.openReplay(file, cli.offline(), cli.inspect);
        desktop.changedTab();
        if (cli.offline()) {
            while (desktop.tabs.active().loading) {
                desktop.tabs.tick(0);
                if (desktop.tabs.active().loading)
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (desktop.tabs.active().error) return 9;
        }
    }
    desktop.changedTab();
    desktop.tabs.active().view.dots3D = !cli.flat;
    if (!cli.offline()) return desktop.run(instance, show);
    if (cli.smoke) return FAILED(desktop.offScreen(nullptr)) ? 5 : 0;

    if (cli.timing) desktop.command(Timing);
    if (cli.panel == DialogKind::Confirm)
        desktop.panel(cli.panel, L"退出将停止所有录制并保存文件。继续退出吗？");
    else if (cli.panel == DialogKind::Error)
        desktop.panel(cli.panel, L"所选文件无法打开，请检查文件路径与读取权限。");
    else if (cli.panel != DialogKind::None)
        desktop.panel(cli.panel);
    return FAILED(desktop.offScreen(cli.snapshot.c_str(), cli.x, cli.y, cli.cycle)) ? 6 : 0;
}
} // namespace bm::shell

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLine(), &argc);
    int code = 1;
    try { if (argv) code = bm::shell::start(instance, show, argc, argv); }
    catch (const std::exception& ex) { OutputDebugStringA(ex.what()); code = 10; }
    LocalFree(argv);
    CoUninitialize();
    return code;
}
