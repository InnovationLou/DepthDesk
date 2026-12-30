#pragma once

#include "toolbar.hpp"
#include "dialogs.hpp"
#include "tabs.hpp"
#include "tabstrip.hpp"
#include "options.hpp"

#include <dwmapi.h>
#include <windowsx.h>

#include <chrono>
#include <cstdlib>
#include <string_view>
#include <thread>

namespace bm::shell {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
constexpr wchar_t windowClass[] = L"DepthDesk.Main";
constexpr wchar_t title[] = L"DepthDesk";
constexpr UINT_PTR timerId = 1;
constexpr UINT frameReady = WM_APP + 17;
enum class Pending { None, CloseTab, Disconnect, Exit, AcknowledgeExit };
namespace fs = std::filesystem;

// SetTimer clamps sub-10ms periods. Arm one high-resolution wait at a time,
// so a busy UI never queues an unbounded backlog of stale refresh requests.
class FrameClock {
    HANDLE timer_ = nullptr;
    PTP_WAIT wait_ = nullptr;
    Clock::time_point deadline_{};
    static void CALLBACK ready(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT) {
        PostMessage(static_cast<HWND>(context), frameReady, 0, 0);
    }
public:
    FrameClock() = default;
    FrameClock(const FrameClock&) = delete;
    FrameClock& operator=(const FrameClock&) = delete;
    void stop() {
        if (wait_) {
            SetThreadpoolWait(wait_, nullptr, nullptr);
            WaitForThreadpoolWaitCallbacks(wait_, TRUE);
            CloseThreadpoolWait(wait_);
            wait_ = nullptr;
        }
        if (timer_) { CloseHandle(timer_); timer_ = nullptr; }
    }
    ~FrameClock() { stop(); }
    bool schedule(HWND window, int fps, bool reset = false) {
        if (reset && !timer_) {
            KillTimer(window, timerId);
            timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                            TIMER_MODIFY_STATE | SYNCHRONIZE);
            if (timer_) wait_ = CreateThreadpoolWait(ready, window, nullptr);
        }
        if (wait_) {
            const auto now = Clock::now();
            const auto period = std::chrono::nanoseconds(1'000'000'000 / fps);
            if (reset || deadline_ + period <= now) deadline_ = now;
            deadline_ += period;
            LARGE_INTEGER due{};
            due.QuadPart = -std::max<LONGLONG>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline_ - now).count() / 100);
            if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                SetThreadpoolWait(wait_, timer_, nullptr);
                return true;
            }
        }
        stop();
        return SetTimer(window, timerId, (1000 + fps / 2) / fps, nullptr) != 0;
    }
};

struct App {
    Tabs tabs;
    TabStrip strip;
    Dialogs dialogs;
    const Options& options;
    fs::path foldersFile;
    Folders folders;
    Pending pending = Pending::None;
    int pendingIndex = -1;
    std::wstring caption;
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> write;
    ComPtr<ID2D1HwndRenderTarget> screen;
    Chart chart;
    Toolbar toolbar;
    FrameClock frames;
    float dpi = 96;
    Clock::time_point previous = Clock::now();
    bool tracking = false;
    bool closing = false;
    int wheelRemainder = 0;
    bool dialogReady = false;
    std::wstring delayedError;

    explicit App(const Options& cli)
        : tabs(!cli.persist ? fs::path{} : cli.profile.empty() ?
               Tabs::defaultPath() : cli.profile / L"subscriptions.txt"), options(cli) {}

    HRESULT init() {
        HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf());
        if (FAILED(hr)) return hr;
        hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(write.GetAddressOf()));
        if (FAILED(hr)) return hr;
        return toolbar.init(write.Get());
    }

    void releaseTarget() {
        chart.reset();
        dialogs.reset();
        toolbar.brush.Reset();
        screen.Reset();
    }

    HRESULT render(ID2D1RenderTarget* target) {
        auto& app = tabs.active();
        if (app.resetChart) { chart.reset(); app.resetChart = false; }
        app.layout.update(target->GetSize(), app.view, app.source == Source::Futu);
        app.prepareView();
        target->BeginDraw();
        target->Clear(D2D1::ColorF(0x091421));
        if (app.hasData()) chart.draw(target, write.Get(), app.layout.bounds, app.market, app.view);
        const int hits = app.hasData() ? chart.hoverCount() : 0;
        const HRESULT bar = toolbar.draw(target, app, hits);
        if (SUCCEEDED(bar)) strip.draw(toolbar, tabs);
        if (dialogs.active()) {
            auto size = target->GetSize();
            dialogs.draw(target, write.Get(), D2D1::RectF(0, 0, size.width, size.height));
        }
        const HRESULT hr = target->EndDraw();
        if (hits < 2 && app.inspecting) app.leaveHover();
        return FAILED(hr) ? hr : bar;
    }

    HRESULT drawWindow(HWND window) {
        if (IsIconic(window)) return S_OK;
        const auto& app = tabs.active();
        const auto name = app.symbol.empty() ? std::wstring(title) : L"DepthDesk   ·   " + app.symbol + L"  /  " +
            (app.source == Source::Futu ? L"富途 OpenD" : L"历史回放   ·   " + app.fileName);
        if (name != caption) { caption = name; SetWindowText(window, name.c_str()); }
        if (!screen) {
            RECT rc{};
            GetClientRect(window, &rc);
            if (rc.right < 1 || rc.bottom < 1) return S_OK;
            auto props = D2D1::RenderTargetProperties();
            props.dpiX = props.dpiY = dpi;
            auto surface = D2D1::HwndRenderTargetProperties(window,
                D2D1::SizeU(static_cast<UINT>(rc.right), static_cast<UINT>(rc.bottom)));
            HRESULT hr = factory->CreateHwndRenderTarget(props, surface, &screen);
            if (FAILED(hr)) return hr;
        }
        return render(screen.Get());
    }

    HRESULT offScreen(const wchar_t* path, int x = -1, int y = -1, int cycle = 0);
    HRESULT smokePanels(ID2D1RenderTarget* target);

    void setupDialogs(HWND window) {
        if (options.persist) {
            try {
                foldersFile = options.profile.empty() ? folderSettingsPath() : options.profile / L"folders.txt";
                folders = loadFolders(foldersFile);
            } catch (const std::exception& ex) {
                folders = defaultFolders();
                delayedError = wide(ex.what());
            }
        } else if (options.offline()) {
            const auto path = fs::current_path() / L"Recordings";
            folders = {path, path};
        } else folders = defaultFolders();
        if (folders.autoRecord && !options.offline()) tabs.setAutoRecord(folders.recording);
        dialogs.init(window, options.offline(), folders);
        dialogReady = true;
    }

    void panel(DialogKind kind, std::wstring message = {}) {
        auto& app = tabs.active();
        app.timingMenuOpen = app.priceMenuOpen = false;
        app.move(-1, -1);
        std::vector<std::wstring> subscribed;
        if (kind == DialogKind::Search) {
            for (int i = 0; i < tabs.count(); ++i) {
                const auto& s = tabs.at(i);
                if (s.source == Source::Futu && s.connected) subscribed.push_back(s.symbol);
            }
        }
        dialogs.open(kind, app, std::move(message), std::move(subscribed));
    }

    // Resolve the session anew on each event. Closing a tab can transfer the
    // previously active session to a background task that flushes its recording.
    void changedTab() {
        auto& app = tabs.active();
        app.timingMenuOpen = app.priceMenuOpen = false;
        app.drag = Drag::None;
        app.move(-1, -1);
        app.resetChart = true;
        app.layout.update(screen ? screen->GetSize() : D2D1::SizeF(previewWidth, previewHeight),
                          app.view, app.source == Source::Futu);
    }

    void select(int index) {
        if (index < 0 || index >= tabs.count() || index == tabs.activeIndex()) return;
        tabs.active().move(-1, -1);
        tabs.switchTo(index);
        changedTab();
    }
    void rotate(int delta) {
        if (tabs.count()) select((tabs.activeIndex() + delta + tabs.count()) % tabs.count());
    }

    void beginExit(HWND window) {
        if (closing) return;
        closing = true;
        tabs.shutdown();
        finishExit(window);
    }
    void finishExit(HWND window) {
        if (tabs.anySaving()) return;
        auto problem = tabs.takeError();
        if (problem.empty()) problem = std::move(delayedError);
        if (!problem.empty()) {
            pending = Pending::AcknowledgeExit;
            panel(DialogKind::Error, problem);
            InvalidateRect(window, nullptr, FALSE);
        } else DestroyWindow(window);
    }

    void confirm(Pending task, int index, const std::wstring& question) {
        pending = task;
        pendingIndex = index;
        panel(DialogKind::Confirm, question);
    }
    void closeTab(int index, bool confirmed = false) {
        if (index < 0 || index >= tabs.count()) return;
        const auto& item = tabs.at(index);
        if (!confirmed && item.recording && !item.automaticRecording()) {
            confirm(Pending::CloseTab, index, L"关闭 " + item.symbol + L" 会停止此标的的录制并保存文件。继续吗？");
            return;
        }
        tabs.close(index);
        changedTab();
        if (!tabs.count()) panel(DialogKind::Search);
    }

    void processResult(HWND window) {
        auto event = dialogs.take();
        if (!event) return;
        const auto task = pending;
        pending = Pending::None;
        if (window) InvalidateRect(window, nullptr, FALSE);
        if (task == Pending::AcknowledgeExit) { DestroyWindow(window); return; }
        if (!event->accepted) return;
        switch (event->kind) {
        case DialogKind::Confirm:
            if (task == Pending::Exit) beginExit(window);
            else if (task == Pending::CloseTab) closeTab(pendingIndex, true);
            else if (task == Pending::Disconnect) tabs.at(pendingIndex).disconnect();
            break;
        case DialogKind::Search:
            if (event->openReplay) { panel(DialogKind::Replay); break; }
            if (event->settings) { panel(DialogKind::Folders); break; }
            tabs.connect(event->code, event->port);
            changedTab();
            break;
        case DialogKind::Replay:
            tabs.openReplay(event->path);
            changedTab();
            break;
        case DialogKind::Record:
            tabs.record(event->path);
            break;
        case DialogKind::Speed:
            tabs.active().rate = event->rate;
            break;
        case DialogKind::Folders:
            event->folders.autoRecord = folders.autoRecord;
            if (options.persist) saveFolders(event->folders, foldersFile);
            folders = event->folders;
            dialogs.setFolders(folders);
            if (folders.autoRecord) tabs.setAutoRecord(folders.recording);
            break;
        default: break;
        }
    }

    void tick(HWND window) {
        const auto now = Clock::now();
        const auto ms = std::chrono::duration<double, std::milli>(now - previous).count();
        previous = now;
        bool dirty = tabs.tick(ms);
        if (closing && pending != Pending::AcknowledgeExit) {
            finishExit(window);
            return;
        }
        if (!closing && !dialogs.active()) {
            auto problem = tabs.takeError();
            if (problem.empty()) problem.swap(delayedError);
            if (!problem.empty()) {
                panel(DialogKind::Error, std::move(problem));
                dirty = true;
            }
        }
        if (dirty && !IsIconic(window)) InvalidateRect(window, nullptr, FALSE);
    }

    void command(Action id) {
        auto& app = tabs.active();
        if (!app.enabled(id)) return;
        switch (id) {
        case Search: panel(DialogKind::Search); break;
        case Connect:
            if (!tabs.count() || app.source != Source::Futu) panel(DialogKind::Search);
            else if (!app.connected) {
                const auto code = app.futuCode;
                tabs.connect(code, app.port);
                changedTab();
            } else if (app.recording && !app.automaticRecording())
                confirm(Pending::Disconnect, tabs.activeIndex(),
                        L"断开 " + app.symbol + L" 会停止录制并保存文件。继续吗？");
            else app.disconnect();
            break;
        case Record:
            if (app.recording) app.stopRecording();
            else panel(DialogKind::Record);
            break;
        case AutoRecord:
            folders.autoRecord = !folders.autoRecord;
            tabs.setAutoRecord(folders.autoRecord ? folders.recording : fs::path{});
            if (options.persist) writeFolderPreferences(folders, foldersFile);
            break;
        case OpenFileAction: panel(DialogKind::Replay); break;
        case Timing:
            if (app.hasData()) {
                app.leaveHover();
                app.priceMenuOpen = app.view.crosshair = false;
                app.timingMenuOpen = !app.timingMenuOpen;
                app.timingMenuSelection = TimingMenu::selected(app,toolbar.fps,false);
            }
            break;
        case OneStep: app.singleStep(); break;
        case Speed: panel(DialogKind::Speed); break;
        case Pause: app.playPause(); break;
        default: app.action(id); break;
        }
    }

    void chooseTiming(HWND window, int item) {
        auto& app = tabs.active();
        if (item >= 0 && !TimingMenu::enabled(app,item)) return;
        app.timingMenuOpen = false;
        if (item < 0) return;
        if (item < TimingMenu::split) {
            app.view.heatIntervalMs = TimingMenu::intervals[item];
            app.view.showHeat = true;
        } else {
            toolbar.fps = TimingMenu::rates[item - TimingMenu::split];
            if (!frames.schedule(window, toolbar.fps, true))
                throw std::runtime_error("无法重新设置刷新定时器");
        }
    }

    bool clickStrip(float x, float y) {
        const auto h = strip.hit(x,y);
        switch (h.action) {
        case TabHit::Select: select(h.index); break;
        case TabHit::Close: closeTab(h.index); break;
        case TabHit::Add: panel(DialogKind::Search); break;
        case TabHit::Prev: rotate(-1); break;
        case TabHit::Next: rotate(1); break;
        case TabHit::Settings: panel(DialogKind::Folders); break;
        default: return false;
        }
        return true;
    }
    void scrub(float x) {
        auto& app = tabs.active();
        const auto b = app.layout.buttons[Seek];
        app.seekFraction = std::clamp((double(x)-b.left-5) / (b.right-b.left-10), 0., 1.);
    }

    D2D1_POINT_2F mouse(LPARAM param) const {
        return {GET_X_LPARAM(param) * 96.f / dpi, GET_Y_LPARAM(param) * 96.f / dpi};
    }
    void cursor() {
        auto& app = tabs.active();
        const auto& v = app.view;
        auto id = IDC_ARROW;
        if (app.timingMenuOpen) {
            if (TimingMenu::enabled(app,TimingMenu::hit(app.layout,v.mouseX,v.mouseY))) id = IDC_HAND;
        } else if (app.priceMenuOpen && PriceMenu::hit(app.layout, v.mouseX, v.mouseY) >= 0) id = IDC_HAND;
        else if (app.drag == Drag::Scale || app.drag == Drag::PricePan ||
                 (app.drag == Drag::None && app.layout.onAxis(v.mouseX, v.mouseY)))
            id = IDC_SIZENS;
        else if (app.drag == Drag::Pan) id = IDC_SIZEALL;
        else if (app.drag == Drag::Time || (app.drag == Drag::None && app.layout.onTime(v.mouseX, v.mouseY)))
            id = IDC_SIZEWE;
        else if (app.drag == Drag::Filter || app.drag == Drag::Bubbles || app.drag == Drag::Seek ||
                 strip.hit(v.mouseX,v.mouseY).action != TabHit::None ||
                 (app.layout.hit(v.mouseX, v.mouseY) != None &&
                  app.enabled(app.layout.hit(v.mouseX, v.mouseY)))) id = IDC_HAND;
        else if (v.crosshair) id = IDC_CROSS;
        SetCursor(LoadCursor(nullptr, id));
    }

    LRESULT message(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == frameReady) {
            frames.schedule(window, toolbar.fps);
            msg = WM_TIMER;
            wp = timerId;
        }
        if (dialogReady) {
            const auto handled = dialogs.handle(window, msg, wp, lp, dpi);
            if (handled || msg == WM_TIMER) processResult(window);
            if (handled) return *handled;
        }
        if (closing && ((msg >= WM_KEYFIRST && msg <= WM_KEYLAST) ||
                        (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST))) return 0;
        auto& app = tabs.active();
        switch (msg) {
        case WM_CREATE: {
            dpi = static_cast<float>(GetDpiForWindow(window));
            const BOOL dark = TRUE;
            DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
            const COLORREF chrome = RGB(17, 24, 33), foreground = RGB(217, 227, 240);
            DwmSetWindowAttribute(window, DWMWA_CAPTION_COLOR, &chrome, sizeof(chrome));
            DwmSetWindowAttribute(window, DWMWA_TEXT_COLOR, &foreground, sizeof(foreground));
            previous = Clock::now();
            return frames.schedule(window, toolbar.fps, true) ? 0 : -1;
        }
        case WM_GETMINMAXINFO: {
            auto info = reinterpret_cast<MINMAXINFO*>(lp);
            const int d = static_cast<int>(GetDpiForWindow(window));
            info->ptMinTrackSize = {MulDiv(818, d, 96), MulDiv(543, d, 96)};
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            auto dc = BeginPaint(window, &ps);
            HRESULT hr = E_FAIL;
            try { hr = drawWindow(window); }
            catch (...) { EndPaint(window, &ps); throw; }
            if (FAILED(hr) && hr != D2DERR_RECREATE_TARGET) {
                // Even device-initialization failures must stay in the dark main window.
                RECT rc{};
                GetClientRect(window, &rc);
                SetDCBrushColor(dc, RGB(15, 22, 31));
                FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(240, 210, 192));
                DrawTextW(dc, L"无法绘制图表，请检查图形设备。", -1, &rc,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            EndPaint(window, &ps);
            if (FAILED(hr)) {
                releaseTarget();
                if (hr == D2DERR_RECREATE_TARGET) InvalidateRect(window, nullptr, FALSE);
            }
            return 0;
        }
        case WM_DPICHANGED: {
            dpi = static_cast<float>(HIWORD(wp));
            releaseTarget();
            const auto rc = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(window, nullptr, rc->left, rc->top, rc->right - rc->left,
                         rc->bottom - rc->top, SWP_NOZORDER | SWP_NOACTIVATE);
            break;
        }
        case WM_SIZE:
            app.leaveHover();
            if (wp == SIZE_MINIMIZED) return 0;
            if (screen && FAILED(screen->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)))))
                releaseTarget();
            break;
        case WM_TIMER:
            if (wp == timerId) tick(window);
            return 0;
        case WM_KILLFOCUS:
            app.timingMenuOpen = app.priceMenuOpen = false;
            break;
        case WM_RBUTTONDOWN: {
            const auto p = mouse(lp);
            if (app.drag != Drag::None) break;
            if (app.layout.hit(p.x,p.y) == Heat || app.layout.onPlot(p.x,p.y) ||
                app.layout.onTime(p.x,p.y)) {
                command(Timing);
                break;
            }
            app.timingMenuOpen = false;
            if (app.layout.hit(p.x,p.y) == Trades && app.hasData()) {
                app.priceMenuOpen = false;
                app.togglePrints();
            } else if (app.layout.onAxis(p.x,p.y) || app.layout.hit(p.x,p.y) == PriceMode) {
                app.leaveHover();
                app.priceMenuOpen = false;
                command(PriceMode);
            } else app.priceMenuOpen = false;
            break;
        }
        case WM_LBUTTONDOWN: {
            const auto p = mouse(lp);
            if (app.timingMenuOpen) {
                chooseTiming(window,TimingMenu::hit(app.layout,p.x,p.y));
                break;
            }
            if (app.priceMenuOpen) {
                const int item = PriceMenu::hit(app.layout, p.x, p.y);
                app.priceMenuOpen = false;
                if (item >= 0) app.selectAxis(static_cast<AxisMode>(item));
                break;
            }
            if (clickStrip(p.x, p.y)) break;
            const auto id = app.layout.hit(p.x,p.y);
            if (id == Seek && app.enabled(Seek)) {
                app.drag = Drag::Seek;
                scrub(p.x);
            } else if (id >= Pause) {
                command(id);
                break;
            }
            else if ((app.hasData() || id != None) && app.enabled(id)) app.press(p.x, p.y, (wp & MK_SHIFT) != 0);
            if (app.drag != Drag::None) SetCapture(window);
            cursor();
            break;
        }
        case WM_LBUTTONDBLCLK: {
            if (app.timingMenuOpen) break;
            const auto p = mouse(lp);
            if (app.layout.onAxis(p.x, p.y)) app.selectAxis(AxisMode::Fit);
            else if (app.layout.onTime(p.x, p.y)) app.showLiveHistory();
            else if (app.layout.onPlot(p.x, p.y)) {
                app.rememberZoom();
                app.latest(true);
            }
            else {
                auto id = app.layout.hit(p.x,p.y);
                if (id < Search || id == OneStep) command(id);
            }
            break;
        }
        case WM_LBUTTONUP: {
            const auto p = mouse(lp);
            const bool seeking = app.drag == Drag::Seek;
            app.drag = Drag::None;
            if (GetCapture() == window) ReleaseCapture();
            if (seeking && app.enabled(Seek)) {
                scrub(p.x);
                app.seekTo(std::llround(app.seekFraction*(app.total-1)), !app.paused);
            }
            app.move(p.x, p.y);
            cursor();
            break;
        }
        case WM_CAPTURECHANGED:
            app.drag = Drag::None;
            break;
        case WM_MOUSELEAVE:
            tracking = false;
            if (app.drag == Drag::None) app.move(-1, -1);
            break;
        case WM_MOUSEMOVE: {
            if (!tracking) {
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
                tracking = TrackMouseEvent(&track) != FALSE;
            }
            const auto p = mouse(lp);
            if (p.x == app.view.mouseX && p.y == app.view.mouseY) return 0;
            if (app.priceMenuOpen) app.priceMenuSelection = PriceMenu::hit(app.layout, p.x, p.y);
            if (app.timingMenuOpen) app.timingMenuSelection = TimingMenu::hit(app.layout,p.x,p.y);
            if (app.drag == Drag::Seek) scrub(p.x);
            app.move(p.x, p.y);
            cursor();
            break;
        }
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) { cursor(); return TRUE; }
            return DefWindowProc(window, msg, wp, lp);
        case WM_MOUSEWHEEL: {
            if (app.priceMenuOpen || app.timingMenuOpen) return 0;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(window, &pt);
            const float x = pt.x * 96.f / dpi, y = pt.y * 96.f / dpi;
            if (app.drag == Drag::None && y >= Layout::tabTop && y < Layout::chartTop) {
                wheelRemainder += GET_WHEEL_DELTA_WPARAM(wp);
                while (std::abs(wheelRemainder) >= WHEEL_DELTA) {
                    const int delta = wheelRemainder > 0 ? -1 : 1;
                    rotate(delta);
                    wheelRemainder += delta * WHEEL_DELTA;
                }
                break;
            }
            if (!app.hasData() || y < app.layout.bounds.top || y > app.layout.bounds.bottom || app.drag != Drag::None)
                return 0;
            app.zoom(x, y, std::pow(1.20, GET_WHEEL_DELTA_WPARAM(wp) / double(WHEEL_DELTA)),
                     app.layout.onAxis(x, y) || (wp & MK_CONTROL));
            app.move(x, y);
            break;
        }
        case WM_KEYDOWN:
            if (app.drag != Drag::None) return 0;
            if (app.timingMenuOpen) {
                auto& i = app.timingMenuSelection;
                if (wp == VK_LEFT || wp == VK_RIGHT) {
                    i = TimingMenu::selected(app,toolbar.fps,wp == VK_RIGHT);
                    break;
                }
                if (wp == VK_DOWN || wp == VK_UP) {
                    const bool rate = i >= TimingMenu::split;
                    if (!TimingMenu::enabled(app,i)) i = TimingMenu::selected(app,toolbar.fps,rate);
                    const int start = rate ? TimingMenu::split : 0;
                    const int length = (rate ? TimingMenu::count : TimingMenu::split) - start;
                    do { i = start + (i - start + (wp == VK_UP ? length - 1 : 1)) % length; }
                    while (!TimingMenu::enabled(app,i));
                    break;
                }
                if (wp == VK_RETURN) { chooseTiming(window,i); break; }
                app.timingMenuOpen = false;
                if (wp == VK_ESCAPE || wp == 'H') break;
            }
            if (app.priceMenuOpen) {
                if (wp == VK_UP || wp == VK_DOWN) {
                    const int current = app.priceMenuSelection < 0 ? static_cast<int>(app.view.axisMode)
                                                                  : app.priceMenuSelection;
                    app.priceMenuSelection = (current + (wp == VK_DOWN ? 1 : PriceMenu::count - 1)) % PriceMenu::count;
                    break;
                }
                app.priceMenuOpen = false;
                if (wp == VK_RETURN && app.priceMenuSelection >= 0)
                    app.selectAxis(static_cast<AxisMode>(app.priceMenuSelection));
                if (wp == VK_ESCAPE || wp == VK_RETURN) break;
            }
            if ((GetKeyState(VK_CONTROL) & 0x8000) && shortcut(wp)) {
                if (lp & (1L<<30)) return 0;
                if (wp == VK_TAB) rotate((GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1);
                else if (wp == 'W') closeTab(tabs.activeIndex());
                else if (wp == VK_OEM_COMMA) panel(DialogKind::Folders);
                else command(wp == 'O' ? OpenFileAction : Search);
            } else if (!app.hasData()) return 0;
            else if (wp == VK_TAB && !(GetKeyState(VK_CONTROL) & 0x8000)) {
                if (!app.view.crosshair) return 0;
                UpdateWindow(window); // Resolve any pending mouse move before selecting.
                app.cycleHover(chart.hoverCount(), GetKeyState(VK_SHIFT) & 0x8000 ? -1 : 1);
            }
            else if (wp == VK_SPACE && !(lp & (1L << 30))) command(Pause);
            else if (wp == VK_OEM_PERIOD) app.singleStep();
            else if (wp == VK_OEM_COMMA && app.source == Source::Replay) app.previousEvent();
            else if (wp == 'H' && !(lp & (1L << 30)) && !(GetKeyState(VK_CONTROL) & 0x8000))
                command(Timing);
            else if (wp == 'B' && !(lp & (1L << 30)) && !(GetKeyState(VK_CONTROL) & 0x8000))
                app.action(DotStyle);
            else if (wp == 'V' && !(lp & (1L << 30)) && !(GetKeyState(VK_CONTROL) & 0x8000))
                app.togglePrints();
            else if (wp == 'Z' && !(lp & (1L << 30)) && !(GetKeyState(VK_CONTROL) & 0x8000) &&
                     app.view.crosshair && app.eventData()) {
                UpdateWindow(window);
                const double t = app.view.showTrades ? chart.hoverTime() : -1.;
                app.focusEvent(t >= 0 ? t : app.view.right+1+(app.view.mouseX-app.layout.plot.right)/app.view.step);
            }
            else if (wp == 'A' && !(lp & (1L << 30)) && !(GetKeyState(VK_CONTROL) & 0x8000))
                app.selectAxis(AxisMode::Fit);
            else if (wp == VK_HOME || wp == VK_END) app.action(Latest);
            else if (wp == VK_ESCAPE) { app.rememberZoom(); app.latest(true); }
            else if (wp == VK_LEFT || wp == VK_RIGHT)
                app.pan((wp == VK_LEFT ? -1. : 1.) * (GetKeyState(VK_SHIFT) & 0x8000 ? 10 : 1));
            else if (GetKeyState(VK_CONTROL) & 0x8000) {
                if (wp == VK_ADD || wp == VK_OEM_PLUS) app.action(ZoomIn);
                else if (wp == VK_SUBTRACT || wp == VK_OEM_MINUS) app.action(ZoomOut);
                else if (wp == '0') { app.rememberZoom(); app.latest(true); }
                else if (wp == 'Z' || wp == 'Y') app.restoreZoom(wp == 'Y');
            }
            break;
        case WM_CLOSE:
            if (pending == Pending::AcknowledgeExit) DestroyWindow(window);
            else if (tabs.anyRecording(false)) {
                confirm(Pending::Exit, -1, L"退出将停止所有录制并保存文件。继续退出吗？");
                InvalidateRect(window, nullptr, FALSE);
            } else beginExit(window);
            return 0;
        case WM_DESTROY:
            frames.stop();
            KillTimer(window, timerId);
            PostQuitMessage(0);
            return 0;
        default: return DefWindowProc(window, msg, wp, lp);
        }
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    }

    static LRESULT CALLBACK dispatch(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
        auto self = reinterpret_cast<App*>(GetWindowLongPtr(window, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<App*>(reinterpret_cast<CREATESTRUCT*>(lp)->lpCreateParams);
            SetWindowLongPtr(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProc(window, msg, wp, lp);
        try { return self->message(window, msg, wp, lp); }
        catch (const std::exception& ex) {
            try {
                if (self->dialogReady && msg != WM_PAINT)
                    self->panel(DialogKind::Error, wide(ex.what()));
                else self->delayedError = wide(ex.what());
                if (msg != WM_PAINT) InvalidateRect(window, nullptr, FALSE);
            } catch (...) { OutputDebugStringA(ex.what()); }
            return 0;
        }
    }

    static bool shortcut(WPARAM key) {
        return key == 'K' || key == 'T' || key == 'W' || key == 'O' ||
               key == VK_TAB || key == VK_OEM_COMMA;
    }

    int run(HINSTANCE instance, int show) {
        WNDCLASS wc{};
        wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = dispatch;
        wc.hInstance = instance;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = windowClass;
        if (!RegisterClass(&wc)) return 2;
        RECT work{};
        SystemParametersInfo(SPI_GETWORKAREA, 0, &work, 0);
        const int d = static_cast<int>(GetDpiForSystem());
        const int w = std::min<int>(work.right - work.left - 24, MulDiv(1456, d, 96));
        const int h = std::min<int>(work.bottom - work.top - 24, MulDiv(977, d, 96));
        HWND window = CreateWindowEx(0, windowClass, title, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            (work.left+work.right-w)/2, (work.top+work.bottom-h)/2, w, h,
            nullptr, nullptr, instance, this);
        if (!window) return 3;
        setupDialogs(window);
        ShowWindow(window, show);
        if (!tabs.count()) panel(DialogKind::Search);
        InvalidateRect(window, nullptr, FALSE);
        MSG msg{};
        while (GetMessage(&msg, nullptr, 0, 0) > 0) {
            // Do not deliver the command's translated character to a newly focused edit box.
            const bool commandKey = msg.message == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000) &&
                ((msg.hwnd == window && shortcut(msg.wParam)) ||
                 (dialogs.kind() == DialogKind::Search &&
                  (msg.wParam == 'O' || msg.wParam == VK_OEM_COMMA)));
            if (!commandKey) TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
        return static_cast<int>(msg.wParam);
    }
};

} // namespace bm::shell
