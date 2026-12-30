#include "window.hpp"
#include "mock_futu.hpp"

#include <cmath>
#include <iostream>

// This executable has no dependency on the OpenD transport.
std::vector<bm::FutuSymbol> bm::fetchFutuSymbols(unsigned short, std::stop_token) { return {}; }

namespace {
using namespace bm;
using namespace bm::shell;

#define CHECK(test) do { if (!(test)) throw std::runtime_error(#test); } while (false)

struct Fixture {
    fs::path dir = fs::temp_directory_path() / (L"DepthDesk-window-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    fs::path record = dir / L"录制", replay = dir / L"回放";
    fs::path capture = record / L"盘中录制.DDR", tail = record / L"关闭时保存.ddr";
    Fixture() { CHECK(fs::create_directory(dir)); }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(record, ec);
        for (const auto& path : {replay, dir / L"folders.txt",
                                 dir / L"subscriptions.txt", dir})
            fs::remove(path, ec);
    }
};

struct HiddenWindow {
    HWND hwnd;
    ~HiddenWindow() { if (IsWindow(hwnd)) DestroyWindow(hwnd); }
};

void key(HWND receiver, WPARAM code, bool ctrl = false, bool shift = false) {
    // Only this test thread's private input queue sees the modifier state.
    // No system input is injected, and the parent window is never shown.
    BYTE previous[256]{}, modifiers[256]{};
    CHECK(GetKeyboardState(previous));
    modifiers[VK_CONTROL] = ctrl ? 0x80 : 0;
    modifiers[VK_SHIFT] = shift ? 0x80 : 0;
    CHECK(SetKeyboardState(modifiers));
    SendMessage(receiver, WM_KEYDOWN, code, 0);
    CHECK(SetKeyboardState(previous));
}

void checkPriceAxis(HWND w, App& app, const auto& wait) {
    auto& replay = app.tabs.active();
    const auto& view = replay.view;
    const auto header = replay.layout.buttons[PriceMode], plot = replay.layout.plot;
    const float axisX = (header.left + header.right) / 2, chartX = (plot.left + plot.right) / 2;
    const float y = (plot.top + plot.bottom) / 2;
    const auto point = [&](float x, float yDip) {
        return MAKELPARAM(std::lround(x * app.dpi / 96), std::lround(yDip * app.dpi / 96));
    };
    const auto axis = point(axisX, y), headerPoint = point(axisX, (header.top + header.bottom) / 2);
    const auto release = [&](LPARAM at) {
        SendMessage(w, WM_LBUTTONUP, 0, at);
        CHECK(replay.drag == Drag::None && GetCapture() != w);
    };
    const auto click = [&](LPARAM at) {
        SendMessage(w, WM_LBUTTONDOWN, MK_LBUTTON, at);
        release(at);
    };
    const auto wheel = [&](LPARAM at, int delta, int flags = 0) {
        POINT pt{GET_X_LPARAM(at), GET_Y_LPARAM(at)};
        CHECK(ClientToScreen(w, &pt));
        SendMessage(w, WM_MOUSEWHEEL, MAKEWPARAM(flags, delta), MAKELPARAM(pt.x, pt.y));
    };

    CHECK(!replay.paused && replay.follow && view.axisMode == AxisMode::Fit);
    CHECK(!view.individual);
    SendMessage(w, WM_KEYDOWN, 'V', 0);
    CHECK(view.individual && view.showTrades);
    const auto printsButton = replay.layout.buttons[Trades];
    SendMessage(w, WM_RBUTTONDOWN, 0, point(printsButton.left + 5, printsButton.top + 5));
    CHECK(!view.individual && view.showTrades);
    const auto initial = replay.position();
    click(headerPoint);
    CHECK(replay.priceMenuOpen && replay.priceMenuSelection == static_cast<int>(AxisMode::Fit));
    CHECK(SUCCEEDED(app.drawWindow(w)));
    wheel(axis, WHEEL_DELTA);
    key(w, VK_UP);
    CHECK(replay.priceMenuSelection == static_cast<int>(AxisMode::Manual));
    key(w, VK_ESCAPE);
    CHECK(!replay.priceMenuOpen && view.axisMode == AxisMode::Fit && view.row == initial.row);

    SendMessage(w, WM_RBUTTONDOWN, MK_RBUTTON, axis);
    SendMessage(w, WM_RBUTTONUP, 0, axis);
    CHECK(replay.priceMenuOpen);
    key(w, VK_DOWN);
    key(w, VK_RETURN);
    CHECK(!replay.priceMenuOpen && view.axisMode == AxisMode::Bbo);
    click(headerPoint);
    const auto item = PriceMenu::item(replay.layout, static_cast<int>(AxisMode::Trades));
    const auto trades = point(axisX, (item.top + item.bottom) / 2);
    SendMessage(w, WM_MOUSEMOVE, 0, trades);
    CHECK(replay.priceMenuSelection == static_cast<int>(AxisMode::Trades));
    click(trades);
    CHECK(!replay.priceMenuOpen && view.axisMode == AxisMode::Trades);
    const auto chart = point(chartX, y);
    wheel(chart, WHEEL_DELTA, MK_CONTROL);
    CHECK(view.axisMode == AxisMode::Last && view.row > initial.row && view.step == initial.step);
    key(w, 'A');
    CHECK(view.axisMode == AxisMode::Fit && view.row == initial.row);
    wheel(axis, WHEEL_DELTA);
    CHECK(view.axisMode == AxisMode::Bbo && view.row > initial.row && view.step == initial.step);
    SendMessage(w, WM_LBUTTONDBLCLK, MK_LBUTTON, axis);
    release(axis);
    CHECK(view.axisMode == AxisMode::Fit && view.row == initial.row);

    // A click alone must not disable automatic scaling or consume an undo step.
    const auto history = replay.undo.size();
    SendMessage(w, WM_LBUTTONDOWN, MK_LBUTTON, axis);
    CHECK(replay.drag == Drag::Scale && GetCapture() == w);
    release(axis);
    CHECK(view.axisMode == AxisMode::Fit && replay.undo.size() == history);
    SendMessage(w, WM_LBUTTONDOWN, MK_LBUTTON, axis);
    const auto up = point(axisX, y - 20);
    SendMessage(w, WM_MOUSEMOVE, MK_LBUTTON, up);
    release(up);
    CHECK(view.axisMode == AxisMode::Bbo && view.row > initial.row);
    const auto scaled = replay.position();
    SendMessage(w, WM_LBUTTONDOWN, MK_LBUTTON | MK_SHIFT, axis);
    CHECK(replay.drag == Drag::PricePan);
    SendMessage(w, WM_MOUSEMOVE, MK_LBUTTON | MK_SHIFT, up);
    key(w, 'A');
    release(up);
    CHECK(view.axisMode == AxisMode::Manual && view.center < scaled.center && view.row == scaled.row);
    CHECK(replay.follow && view.right == scaled.right);
    key(w, 'A');
    CHECK(view.axisMode == AxisMode::Fit && view.center == initial.center);

    // A little horizontal jitter during a vertical drag must not detach playback.
    wheel(chart, -WHEEL_DELTA);
    CHECK(view.step < initial.step && replay.follow && !replay.paused);
    SendMessage(w, WM_LBUTTONDOWN, MK_LBUTTON, chart);
    CHECK(replay.drag == Drag::Pan);
    const auto down = point(chartX + 2, y + 24);
    SendMessage(w, WM_MOUSEMOVE, MK_LBUTTON, down);
    release(down);
    CHECK(view.axisMode == AxisMode::Manual && view.center > initial.center && replay.follow);
    const auto panned = replay.position();
    app.tabs.tick(Market::interval_ms);
    wait([&] { return replay.market.last() > panned.right; });
    CHECK(SUCCEEDED(app.drawWindow(w)));
    CHECK(replay.follow && view.right == replay.market.last() && view.center == panned.center);
    key(w, 'A');
    CHECK(view.axisMode == AxisMode::Fit && view.step == panned.step);
}

void run() {
    const auto acceptsReplay = [](std::wstring file) {
        wchar_t app[] = L"DepthDesk", flag[] = L"--replay";
        wchar_t* args[] = {app, flag, file.data()};
        Options parsed;
        return parsed.parse(3, args) && parsed.replay.size() == 1 && parsed.replay.front() == file;
    };
    CHECK(acceptsReplay(L"行情.DdR") && acceptsReplay(L"NVDA.ddr"));
    CHECK(!acceptsReplay(L"行情.csv") && !acceptsReplay(L"行情.events") &&
          !acceptsReplay(L"行情.ddr.bak") && !acceptsReplay(L"行情"));
    Fixture files;
    Options options;
    options.profile = files.dir;
    saveFolders({files.dir, files.dir}, files.dir / L"folders.txt");
    App app(options);
    CHECK(SUCCEEDED(app.init()));
    auto& tabs = app.tabs;
    auto& dialogs = app.dialogs;
    tabs.restore();
    CHECK(!tabs.count());

    WNDCLASS wc{};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = App::dispatch;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = L"DepthDesk.Window.Test";
    CHECK(RegisterClass(&wc));
    const int dpi = static_cast<int>(GetDpiForSystem());
    HiddenWindow owner{CreateWindowEx(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, 0, 0,
        MulDiv(1456,dpi,96), MulDiv(977,dpi,96), nullptr, nullptr, wc.hInstance, &app)};
    const HWND w = owner.hwnd;
    CHECK(w && !IsWindowVisible(w));
    app.setupDialogs(w);
    // Drive two real timer notifications in this hidden window, including the
    // re-arm after the first tick. Older Windows builds may use WM_TIMER.
    for (int pulse = 0; pulse < 2; ++pulse) {
        MSG msg{};
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        while (!PeekMessage(&msg,w,frameReady,frameReady,PM_REMOVE) &&
               !PeekMessage(&msg,w,WM_TIMER,WM_TIMER,PM_REMOVE)) {
            CHECK(Clock::now() < deadline);
            Sleep(2);
        }
        const auto before = app.previous;
        DispatchMessage(&msg);
        CHECK(app.previous > before);
    }
    const auto paint = [&] { CHECK(SUCCEEDED(app.drawWindow(w))); };
    const auto wait = [&](auto ready) {
        const auto deadline = Clock::now() + std::chrono::seconds(6);
        while (!ready()) {
            CHECK(Clock::now() < deadline);
            Sleep(4);
            SendMessage(w, WM_TIMER, timerId, 0);
        }
    };
    const auto click = [&](float x, float y) {
        const auto px = [&](float value) { return static_cast<int>(value * app.dpi / 96); };
        SendMessage(w, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(px(x), px(y)));
    };
    app.panel(DialogKind::Search);
    paint();
    HWND first = GetDlgItem(w,4600), second = GetDlgItem(w,4601);
    CHECK(IsWindow(first) && IsWindow(second));
    SetWindowText(first,L"谷歌");
    key(first,'A',true);
    SendMessage(first, WM_CHAR, 1, 0);
    CHECK(SendMessage(first, EM_GETSEL, 0, 0) == MAKELPARAM(0,2));
    SetWindowText(second,L"0");
    key(first,VK_DOWN);
    key(first,VK_RETURN);
    CHECK(dialogs.kind() == DialogKind::Search && !tabs.count());
    SetWindowText(second,L"22222");
    key(second,VK_RETURN);
    CHECK(!dialogs.active() && tabs.count() == 1 && tabs.active().symbol == L"GOOG" &&
          tabs.active().port == 22222 && tabs.active().connected);
    key(w,'T',true);
    paint();
    SetWindowText(first,L"苹果");
    key(first,VK_RETURN);
    CHECK(tabs.count() == 2 && tabs.active().symbol == L"AAPL");
    key(w,VK_TAB,true,true);
    CHECK(tabs.activeIndex() == 0);
    key(w,VK_TAB,true);
    CHECK(tabs.activeIndex() == 1);
    key(w,'W',true);
    CHECK(tabs.count() == 1 && tabs.active().symbol == L"GOOG");

    // A real time-axis double-click fits the whole live cache, even as it grows.
    for (int i = 0; i < 12000; ++i) tabs.tick(Market::interval_ms);
    paint();
    auto& live = tabs.active();
    const auto timeAxis = MAKELPARAM(std::lround(400 * app.dpi / 96),
                                    std::lround((live.layout.bounds.bottom - 10) * app.dpi / 96));
    const double initialStep = live.view.step;
    SendMessage(w, WM_LBUTTONDBLCLK, MK_LBUTTON, timeAxis);
    SendMessage(w, WM_LBUTTONUP, 0, timeAxis);
    const auto fitsLive = [&] {
        return live.follow && live.market.first() == 0 && live.view.right == live.market.head() &&
               std::abs(live.view.right + 1 - live.width() / live.view.step) < 1.e-6;
    };
    CHECK(fitsLive());
    tabs.tick(Market::interval_ms);
    CHECK(fitsLive());
    key(w, 'Z', true);
    CHECK(live.view.step == initialStep);
    key(w, 'Y', true);
    CHECK(fitsLive());
    key(w, VK_ESCAPE);
    CHECK(live.view.step == initialStep);

    key(w,'K',true);
    paint();
    key(first,'O',true);
    CHECK(dialogs.kind() == DialogKind::Replay);
    key(second,VK_ESCAPE);
    key(w,'K',true);
    key(first,VK_OEM_COMMA,true);
    CHECK(dialogs.kind() == DialogKind::Folders);
    paint();
    SetWindowText(first,files.record.c_str());
    SetWindowText(second,files.replay.c_str());
    key(second,VK_RETURN);
    auto restored = loadFolders(files.dir / L"folders.txt");
    CHECK(!dialogs.active() && restored.recording == files.record && restored.replay == files.replay);

    paint();
    const auto toggle = tabs.active().layout.buttons[AutoRecord];
    CHECK(toggle.right > toggle.left && !live.autoRecordEnabled());
    click(toggle.right - 15, toggle.top + 10);
    CHECK(!dialogs.active() && live.automaticRecording() && live.recordingPath().parent_path() == files.record);
    CHECK(loadFolders(files.dir / L"folders.txt").autoRecord);
    paint();
    const auto saved = live.recordingPath();
    {
        // The restored subscription starts before the window loads folder settings.
        App other(options);
        other.tabs.restore();
        other.setupDialogs(nullptr);
        other.tabs.tick(100);
        const auto& session = other.tabs.active();
        CHECK(session.autoRecordEnabled() && session.automaticRecording() && session.recordingPath() != saved);
        CHECK(session.recordingPath().parent_path() == files.record);
        other.tabs.shutdown();
        for (int i = 0; i < 500 && other.tabs.anySaving(); ++i) { Sleep(2); other.tabs.tick(0); }
        CHECK(!other.tabs.anySaving() && other.tabs.takeError().empty());
    }
    click(toggle.left + 10, toggle.top + 10);
    CHECK(!live.autoRecordEnabled() && !live.recording && !loadFolders(files.dir / L"folders.txt").autoRecord);
    wait([&] { return !tabs.anySaving(); });
    CHECK(!dialogs.active() && saved.extension() == L".ddr" && fs::file_size(saved) > 0);

    key(w,'K',true);
    paint();
    SetWindowText(first,L"NVDA");
    key(first,VK_RETURN);
    tabs.tick(100);
    CHECK(tabs.count() == 2 && tabs.active().source == Source::Futu &&
          tabs.active().symbol == L"NVDA" && tabs.active().hasData());
    paint();
    auto capture = [&](const fs::path& file) {
        const auto r = tabs.active().layout.buttons[Record];
        CHECK(r.left == tabs.active().layout.buttons[Connect].right + 6);
        click(r.left+5,r.top+5);
        CHECK(dialogs.kind() == DialogKind::Record);
        paint();
        wchar_t proposed[128]{};
        GetWindowText(second,proposed,static_cast<int>(std::size(proposed)));
        CHECK(std::wstring_view(proposed).starts_with(L"FUTU-NVDA-") &&
              std::wstring_view(proposed).ends_with(L".ddr"));
        for (const auto suffix : {L".csv", L".events"}) {
            const auto invalid = fs::path(file).replace_extension(suffix);
            SetWindowText(second,invalid.c_str());
            key(second,VK_RETURN);
            CHECK(dialogs.kind() == DialogKind::Record && !tabs.active().recording && !fs::exists(invalid));
        }
        SetWindowText(second,(file == files.tail ? file.stem() : file.filename()).c_str());
        key(second,VK_RETURN);
        CHECK(!dialogs.active() && tabs.active().recording && tabs.active().recordingPath() == file);
        for (int i = 0; i < 3; ++i) tabs.tick(100);
    };
    capture(files.capture);
    key(w,VK_TAB,true);
    CHECK(tabs.activeIndex() == 0 && tabs.at(1).recording);
    for (int i = 0; i < 3; ++i) tabs.tick(100);
    key(w,VK_TAB,true);
    key(w,'W',true);
    CHECK(dialogs.kind() == DialogKind::Confirm);
    key(w,VK_ESCAPE);
    CHECK(tabs.count() == 2 && tabs.active().recording);
    app.command(Record);
    wait([&] { return !tabs.anySaving(); });
    CHECK(fs::file_size(files.capture) > 0);

    key(w,'O',true);
    paint();
    wchar_t path[32768]{};
    GetWindowText(first, path, static_cast<int>(std::size(path)));
    CHECK(files.replay == path);
    SetWindowText(second,files.capture.c_str());
    key(second,VK_RETURN);
    wait([&] { return !tabs.active().loading; });
    CHECK(tabs.count() == 3 && !tabs.active().error && tabs.active().source == Source::Replay &&
          tabs.active().total >= 7 && tabs.active().symbol == L"NVDA");
    CHECK(SetWindowPos(w,nullptr,0,0,MulDiv(820,dpi,96),MulDiv(560,dpi,96),
                       SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
    paint();
    const auto& layout = tabs.active().layout;
    CHECK(layout.compact && layout.buttons[Seek].right - layout.buttons[Seek].left > 100);
    CHECK(layout.buttons[AutoRecord].right == 0 && !tabs.active().enabled(AutoRecord));
    checkPriceAxis(w, app, wait);
    // Snapshot-only DDR recordings can coarsen their snapshots but cannot
    // invent sub-frame timing, including at the minimum window width.
    auto& replay = tabs.active();
    const auto timing = layout.buttons[Timing];
    CHECK(timing.left > 408 && timing.right <= layout.bounds.right);
    CHECK(app.toolbar.fps == 40 && !replay.eventData());
    click(timing.left+12,timing.top+10);
    CHECK(replay.timingMenuOpen && !replay.priceMenuOpen);
    CHECK(TimingMenu::item(layout,0).top-34 > Layout::chartTop);
    paint();
    const auto choose = [&](int index) {
        const auto b = TimingMenu::item(layout,index);
        click(b.left+10,b.top+10);
    };
    choose(1);
    CHECK(replay.timingMenuOpen && replay.heatInterval() == 100);
    choose(TimingMenu::split-2);
    CHECK(!replay.timingMenuOpen && replay.heatInterval() == 500);
    key(w,'H');
    key(w,VK_RIGHT);
    key(w,VK_DOWN);
    key(w,VK_RETURN);
    CHECK(app.toolbar.fps == 60 && replay.heatInterval() == 500 && !replay.timingMenuOpen);
    key(w,'H');
    choose(TimingMenu::count-1);
    CHECK(app.toolbar.fps == 120);
    key(w,'H');
    key(w,VK_ESCAPE);
    CHECK(!replay.timingMenuOpen && app.toolbar.fps == 120);
    replay.seekTo(1);
    wait([&] { return !replay.loading; });
    key(w,VK_OEM_COMMA);
    wait([&] { return !replay.loading; });
    CHECK(replay.market.last() == 0 && replay.paused && !dialogs.active());
    key(w,VK_OEM_PERIOD);
    wait([&] { return !replay.loading && replay.market.last() == 1; });
    CHECK(replay.heatInterval() == 500);
    const auto speed = tabs.active().layout.buttons[Speed];
    click(speed.left+10,speed.top+10);
    CHECK(dialogs.kind() == DialogKind::Speed);
    key(w,VK_DOWN);
    key(w,VK_RETURN);
    CHECK(tabs.active().rate == 2 && !dialogs.active());
    key(w,'W',true);
    CHECK(tabs.count() == 2 && tabs.active().source == Source::Futu && tabs.active().symbol == L"NVDA");
    tabs.connect(L"PREVIEW",22222);
    app.changedTab();
    tabs.tick(25);
    paint();
    auto& preview = tabs.active();
    CHECK(preview.eventData() && !preview.heatInterval() && app.toolbar.fps == 120);
    const auto plot = preview.layout.plot;
    SendMessage(w, WM_RBUTTONDOWN, 0, MAKELPARAM(std::lround((plot.left+15)*app.dpi/96),
                                                std::lround((plot.top+15)*app.dpi/96)));
    CHECK(preview.timingMenuOpen && !preview.view.crosshair);
    key(w,VK_ESCAPE);
    CHECK(!preview.timingMenuOpen);
    const auto heat = preview.layout.buttons[Heat];
    SendMessage(w, WM_RBUTTONDOWN, 0, MAKELPARAM(std::lround((heat.left+5)*app.dpi/96),
                                                std::lround((heat.top+5)*app.dpi/96)));
    CHECK(preview.timingMenuOpen);
    const auto head = preview.market.head();
    key(w,VK_DOWN);
    key(w,VK_RETURN);
    CHECK(preview.heatInterval() == 1 && preview.market.head() == head);
    key(w,'H');
    key(w,VK_UP);
    key(w,VK_RETURN);
    CHECK(preview.heatInterval() == 0 && preview.market.head() == head);
    key(w,'W',true);
    CHECK(tabs.count() == 2 && tabs.active().symbol == L"NVDA");
    paint();
    capture(files.tail);
    SendMessage(w, WM_CLOSE, 0, 0);
    CHECK(dialogs.kind() == DialogKind::Confirm);
    key(w,VK_ESCAPE);
    CHECK(!dialogs.active() && tabs.active().recording);
    SendMessage(w, WM_CLOSE, 0, 0);
    key(w,VK_RETURN);
    wait([&] { return !IsWindow(w); });
    CHECK(fs::file_size(files.tail) > 0);
    Tabs reopened(files.dir / L"subscriptions.txt");
    reopened.restore();
    CHECK(reopened.count() == 2 && reopened.at(0).symbol == L"GOOG" &&
          reopened.active().symbol == L"NVDA" &&
          reopened.active().port == 22222 && reopened.active().connected);
}
} // namespace

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED))) return 1;
    int result = 0;
    try { run(); }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; result = 1; }
    CoUninitialize();
    return result;
}
