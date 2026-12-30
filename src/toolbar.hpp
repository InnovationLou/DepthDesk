#pragma once

#include "session.hpp"

#include <wrl/client.h>
#include <cwchar>

namespace bm {

// Keep the drop-down inside the ladder. Drawing and input share these DIP bounds.
struct PriceMenu {
    static constexpr int count = static_cast<int>(AxisMode::Manual) + 1;

    static D2D1_RECT_F item(const Layout& layout, int index) {
        const auto p = layout.plot;
        const float height = std::clamp(std::floor((p.bottom - p.top - 8) / count), 0.f, 46.f);
        const float y = p.top + 4 + index * height;
        return {p.right + 4, y, layout.bounds.right - 4, y + height};
    }

    static int hit(const Layout& layout, float x, float y) {
        for (int i = 0; i < count; ++i) {
            const auto b = item(layout, i);
            if (x >= b.left && x < b.right && y >= b.top && y < b.bottom) return i;
        }
        return -1;
    }
};

struct TimingMenu {
    static constexpr std::array intervals{0, 1, 5, 10, 25, 50, 100, 500, 1000};
    static constexpr std::array rates{10, 20, 40, 60, 120};
    static constexpr int split = static_cast<int>(intervals.size());
    static constexpr int count = split + static_cast<int>(rates.size());
    static constexpr int defaultFps = 40;

    static bool enabled(const Workspace& app, int i) {
        return i >= 0 && i < count && (i >= split || intervals[i] >= Market::interval_ms || app.eventData());
    }
    static int selected(const Workspace& app, int fps, bool rate) {
        if (rate) return split + static_cast<int>(std::find(rates.begin(),rates.end(),fps) - rates.begin());
        return static_cast<int>(std::find(intervals.begin(),intervals.end(),app.heatInterval()) - intervals.begin());
    }
    static D2D1_RECT_F item(const Layout& layout, int i) {
        const bool rate = i >= split;
        const float x = layout.bounds.right - (rate ? 137 : 265);
        const float y = layout.bounds.bottom - 8 - (split - (rate ? i - split : i)) * 27.f;
        return {x,y,x+122,y+26};
    }
    static int hit(const Layout& layout, float x, float y) {
        for (int i = 0; i < count; ++i) {
            const auto b = item(layout,i);
            if (x >= b.left && x < b.right && y >= b.top && y < b.bottom) return i;
        }
        return -1;
    }
};

struct Toolbar {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    enum Font { Label, Symbol, Number, Hint, TabTitle, Count };
    static constexpr unsigned mint = 0x36cfac, rose = 0xfd6378, blue = 0x74c0ff;
    static constexpr unsigned text = 0xd5dfeb, muted = 0x92a4b8, panel = 0x151c25;
    Ptr<IDWriteTextFormat> fonts[Count];
    Ptr<ID2D1SolidColorBrush> brush;
    ID2D1RenderTarget* rt = nullptr;
    int fps = TimingMenu::defaultFps;

    HRESULT init(IDWriteFactory* write) {
        const wchar_t* faces[] = {L"Microsoft YaHei UI", L"Segoe UI", L"Consolas", L"Microsoft YaHei UI", L"Segoe UI"};
        const float sizes[] = {13, 19, 15, 12, 13};
        for (int n = 0; n < Count; ++n) {
            auto hr = write->CreateTextFormat(faces[n], nullptr,
                n == TabTitle ? DWRITE_FONT_WEIGHT_SEMI_BOLD :
                n == Symbol || n == Number ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, sizes[n], L"zh-CN", &fonts[n]);
            if (FAILED(hr)) return hr;
            fonts[n]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fonts[n]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        return S_OK;
    }

    ID2D1SolidColorBrush* color(unsigned c) {
        brush->SetColor(D2D1::ColorF(c));
        return brush.Get();
    }
    void box(D2D1_RECT_F b, unsigned c, float r = 0) {
        if (r > 0) rt->FillRoundedRectangle(D2D1::RoundedRect(b, r, r), color(c));
        else rt->FillRectangle(b, color(c));
    }
    void line(float x, float y, float x2, float y2, unsigned c, float w = 1) {
        rt->DrawLine({x,y}, {x2,y2}, color(c), w);
    }
    void label(const wchar_t* s, D2D1_RECT_F b, unsigned c, Font f = Label,
               DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_CENTER) {
        fonts[f]->SetTextAlignment(align);
        rt->DrawText(s, static_cast<UINT32>(std::wcslen(s)), fonts[f].Get(), b, color(c),
                     D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    void priceMenu(const Workspace& app) {
        static constexpr const wchar_t* details[] = {
            L"适配可见时段的报价和成交", L"固定档距，跟随买一卖一",
            L"适配可见时段的成交价范围", L"固定档距，跟随最新成交价", L"固定纵轴位置和档距"
        };
        const auto first = PriceMenu::item(app.layout, 0);
        const auto last = PriceMenu::item(app.layout, PriceMenu::count - 1);
        if (first.bottom <= first.top) return;
        box({first.left-4,first.top-4,last.right+4,last.bottom+4}, 0x415974, 5);
        box({first.left-3,first.top-3,last.right+3,last.bottom+3}, 0x111c2a, 4);
        for (int i = 0; i < PriceMenu::count; ++i) {
            const auto b = PriceMenu::item(app.layout, i);
            const bool active = static_cast<int>(app.view.axisMode) == i;
            const bool hot = app.priceMenuSelection == i;
            if (hot || active) box(b, hot ? 0x294763 : 0x19344d, 3);
            const float x = b.left + 24;
            const bool twoLines = b.bottom - b.top >= 38;
            const float mid = (b.top + b.bottom) * .5f;
            const auto title = D2D1::RectF(x,b.top,b.right-8,twoLines ? mid + 2 : b.bottom);
            label(axisTitle(static_cast<AxisMode>(i)), title, active ? blue : text, Label, DWRITE_TEXT_ALIGNMENT_LEADING);
            if (i == 0) label(L"A", title, muted, Hint, DWRITE_TEXT_ALIGNMENT_TRAILING);
            if (twoLines) label(details[i], {x,mid-2,b.right-4,b.bottom-1},
                                hot || active ? 0xb7cce1 : muted, Hint, DWRITE_TEXT_ALIGNMENT_LEADING);
            if (active) {
                const float y = (title.top + title.bottom) * .5f;
                line(x-17,y,x-14,y+3,blue,1.7f);
                line(x-14,y+3,x-8,y-4,blue,1.7f);
            }
        }
    }

    void timing(const Workspace& app, bool hot) {
        const auto button = app.layout.buttons[Timing];
        const auto interval = app.heatInterval();
        const auto value = interval ? std::to_wstring(interval) + L" ms" : std::wstring(L"逐事件");
        box(button, hot || app.timingMenuOpen ? 0x294763 : 0x1b354e, 4);
        label((L"热图 " + value + L"  ·  " + std::to_wstring(fps) + L" FPS   ▴").c_str(), button, blue, Hint);
        if (!app.timingMenuOpen) return;
        const auto a = TimingMenu::item(app.layout,0), b = TimingMenu::item(app.layout,TimingMenu::split);
        const float bottom = app.layout.bounds.bottom - 3;
        box({a.left-7,a.top-34,b.right+7,bottom},0x415974,5);
        box({a.left-6,a.top-33,b.right+6,bottom-1},0x111c2a,4);
        label(L"热图时间粒度",{a.left,a.top-32,a.right,a.top},muted,Hint);
        label(L"目标刷新率",{b.left,b.top-32,b.right,b.top},muted,Hint);
        const int heat = TimingMenu::selected(app,fps,false), rate = TimingMenu::selected(app,fps,true);
        for (int i = 0; i < TimingMenu::count; ++i) {
            const auto r = TimingMenu::item(app.layout, i);
            const bool enabled = TimingMenu::enabled(app,i), on = i == heat || i == rate;
            const bool hover = enabled && app.timingMenuSelection == i;
            if (on || hover) box(r, hover ? 0x294763 : 0x19344d, 3);
            if (on) box({r.left+4,r.top+6,r.left+7,r.bottom-6},blue,1);
            const auto caption = i >= TimingMenu::split ?
                std::to_wstring(TimingMenu::rates[i - TimingMenu::split]) + L" FPS" :
                i ? std::to_wstring(TimingMenu::intervals[i]) + L" ms" : std::wstring(L"逐事件");
            label(caption.c_str(), r, !enabled ? 0x60738a : on ? blue : text);
        }
        const auto note = [&](int n, const wchar_t* s) {
            const float y = bottom - 86 + 21.f*n;
            label(s,{b.left,y,b.right,y+21},muted,Hint);
        };
        note(0, app.eventData() ? L"每段取末次盘口" : L"快照最细 100 ms");
        note(1, L"仅改变显示");
        note(2, L"不影响录制与单步");
    }

    void icon(Action id, float x, unsigned c, bool paused) {
        constexpr float y = 24.5f;
        switch (id) {
        case Heat:
            for (int i = 0; i < 3; ++i) {
                float yi = y - 4 + 4*i;
                line(x - 7, yi, x + (i == 1 ? 7 : 3), yi, c, 2);
            }
            break;
        case Trades:
            rt->FillEllipse({{x+2,y-2}, 4.5f,4.5f}, color(c));
            rt->FillEllipse({{x-5,y+3}, 2.5f,2.5f}, color(c));
            break;
        case Quotes:
            line(x-7,y+4,x-2,y+4,c,2);
            line(x-2,y+5,x-2,y-1,c,2);
            line(x-2,y,x+3,y,c,2);
            line(x+3,y+1,x+3,y-5,c,2);
            line(x+3,y-4,x+7,y-4,c,2);
            break;
        case Volume:
            for (int i = 0; i < 3; ++i) line(x-5+i*5,y+5,x-5+i*5,y-1-i*3,c,3);
            break;
        case ZoomOut: case ZoomIn:
            line(x-5,y,x+5,y,c,1.6f);
            if (id == ZoomIn) line(x,y-5,x,y+5,c,1.6f);
            break;
        case Pause:
            if (paused) {
                for (int i = 0; i <= 8; ++i)
                    line(x+i-3, y-6+i*.7f, x+i-3, y+6-i*.7f, c, 1.3f);
            } else {
                line(x-3,y-5,x-3,y+5,c,3);
                line(x+3,y-5,x+3,y+5,c,3);
            }
            break;
        case Latest:
            line(x-6,y-5,x,y,c,1.75f);
            line(x,y,x-6,y+5,c,1.75f);
            line(x+4,y-6,x+4,y+6,c,2);
            break;
        default: break;
        }
    }

    void sources(const Session& app, Action hovered) {
        const auto& layout = app.layout;
        const float w = layout.bounds.right;
        box({0,49,w,91}, 0x111923);
        line(0,90.5f,w,90.5f,0x2a3848);
        auto control = [&](Action id, const wchar_t* caption, unsigned c = text) {
            auto b = layout.buttons[id];
            const bool enabled = app.enabled(id);
            const bool active = id == Search || (id == OpenFileAction && app.source == Source::Replay);
            box(b, !enabled ? 0x18212c : hovered == id ? 0x32495f :
                   active ? 0x1b354e : 0x212c38, 4);
            if (id == Record) {
                rt->FillEllipse({{b.left+12,70},4,4}, color(enabled ? rose : 0x526071));
                b.left += 12;
            } else if (id == Search) {
                rt->DrawEllipse({{b.left+13,69},4.5f,4.5f},color(blue),1.5f);
                line(b.left+16,72,b.left+20,76,blue,1.5f);
                b.left += 15;
            }
            label(caption, b, !enabled ? 0x647688 : active ? blue : c, Hint);
        };
        control(Search, L"搜索标的");
        control(Connect, app.connected ? L"断开富途" :
                app.source == Source::Futu && !app.symbol.empty() ? L"重新连接" : L"连接富途",
                app.connected ? rose : mint);
        control(Record, app.saving ? L"保存中" : app.recording ? L"停止录制" : L"开始录制",
                app.recording ? rose : text);
        if (app.source == Source::Futu) {
            const auto b = layout.buttons[AutoRecord];
            const bool on = app.autoRecordEnabled();
            const bool hot = hovered == AutoRecord;
            box(b, on ? (hot ? 0x1a4949 : 0x143535) : (hot ? 0x32495f : 0x212c38), 4);
            const float right = b.right - (layout.compact ? 8 : 12);
            label(L"自动录制", {b.left,b.top,right-28,b.bottom}, on ? mint : text, Hint);
            box({right-28,62,right,78}, on ? mint : 0x526579, 8);
            rt->FillEllipse({{right-(on ? 8 : 20),70},6,6}, color(on ? 0x0c302c : 0xf1f6fc));
        }
        control(OpenFileAction, L"打开回放");
        const auto seek = layout.buttons[Seek];
        if (app.source == Source::Replay && app.total > 0) {
            control(OneStep, app.eventData() ? L"逐事件" : L"单步");
            wchar_t value[80];
            swprintf_s(value, L"%g×  ▾", app.rate);
            control(Speed, value);
            const auto ratio = app.drag == Drag::Seek || app.loading ? app.seekFraction :
                static_cast<double>(app.market.last()) / std::max<std::int64_t>(1, app.total - 1);
            const auto frame = std::llround(ratio * (app.total - 1));
            const auto x = seek.left + 5 + static_cast<float>(ratio) * (seek.right - seek.left - 10);
            line(seek.left + 5,70,seek.right - 5,70,0x364b60,4);
            line(seek.left + 5,70,x,70,blue,4);
            rt->FillEllipse({{x,70},5,5}, color(hovered == Seek ? 0xffffff : blue));
            auto clock = [](std::int64_t index) {
                const auto t = index * Market::interval_ms / 1000;
                wchar_t buf[40];
                swprintf_s(buf, L"%02lld:%02lld:%02lld.%lld", t / 3600, t / 60 % 60, t % 60, index % 10);
                return std::wstring(buf);
            };
            const auto times = clock(frame) + L" / " + clock(app.total - 1);
            label(times.c_str(), {seek.right,49,w-10,91}, text, Hint, DWRITE_TEXT_ALIGNMENT_TRAILING);
        } else {
            std::wstring message = app.notice;
            if (app.recording && !app.error)
                message = (app.automaticRecording() ? L"自动录制中 · " : L"录制中 · ") + app.symbol + L"     " + message;
            else if (!app.recordMessage.empty() && !app.error && app.saveFailed)
                message = app.recordMessage;
            else if (app.source == Source::Futu && app.symbol.empty())
                message = L"Ctrl+K 添加订阅     Ctrl+O 打开回放";
            float end = w - 12;
            if (app.source == Source::Futu && app.hasData() && w >= 1120 && !app.error && !app.saveFailed) {
                const auto t = app.market.timestamp_ms(app.market.first()) / 1000 % 86400;
                wchar_t history[64];
                const bool full = app.fitLive && app.view.right == app.market.head();
                swprintf_s(history, L"最早 %02lld:%02lld:%02lld   ·   %s", t / 3600, t / 60 % 60, t % 60,
                           full ? L"已显示全部" : L"双击时间轴看全部");
                label(history, {end-232,49,end,91}, full ? mint : muted, Hint, DWRITE_TEXT_ALIGNMENT_TRAILING);
                end -= 242;
            }
            label(message.c_str(), {layout.buttons[OpenFileAction].right + 16,49,end,91},
                  app.error || app.recording || app.saveFailed ? rose : muted,
                  Hint, DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        if (!app.hasData() && (app.source != Source::Futu || !app.symbol.empty())) {
            const float y = (layout.bounds.top + layout.bounds.bottom) * .5f;
            const auto headline = app.source == Source::Replay ? L"历史回放" : L"富途 OpenD";
            label(headline, {10,y-49,w-10,y-14}, blue, Symbol);
            fonts[Label]->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            label(app.notice.c_str(), {32,y-10,w-32,y+44}, app.error ? rose : text);
            fonts[Label]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            if (app.source == Source::Futu)
                label(L"请确认本机富途已登录，OpenAPI 服务、端口和美股行情权限可用。",
                      {20,y+46,w-20,y+78}, muted, Hint);
        }
    }

    HRESULT draw(ID2D1RenderTarget* target, const Session& app, int hoverCount) {
        if (!brush) {
            auto hr = target->CreateSolidColorBrush(D2D1::ColorF(text), &brush);
            if (FAILED(hr)) return hr;
        }
        rt = target;
        const auto& l = app.layout;
        const auto& v = app.view;
        const auto hovered = l.hit(v.mouseX, v.mouseY);
        const float w = l.bounds.right, sy = l.bounds.bottom;
        const bool compact = l.compact;
        box({0,0,w,49}, panel);
        box({0,sy,w,sy+27}, panel);
        line(0,48.5f,w,48.5f,0x303c4b);
        line(0,sy+.5f,w,sy+.5f,0x303c4b);

        sources(app, hovered);
        const bool empty = app.source == Source::Futu && app.symbol.empty();
        const auto displayCode = empty ? std::wstring(L"—") : app.symbol.size() > 7 ?
            app.symbol.substr(0,3) + L"…" + app.symbol.substr(app.symbol.size() - 3) : app.symbol;
        label(displayCode.c_str(), {5,0,74,49}, 0xf0f5fc, app.symbol.size() > 5 ? Hint : Symbol);
        const bool replay = app.source == Source::Replay;
        box({76,14,138,35}, empty ? 0x243143 : replay ? 0x1b354e : 0x143535, 4);
        label(empty ? L"未订阅" : replay ? L"历史回放" : L"富途美股",
              {76,14,138,35}, empty ? muted : replay ? blue : mint, Hint);
        Column partial;
        const auto lastFrame = static_cast<std::int64_t>(std::ceil(v.right));
        const auto* book = app.hasData() ? &app.market.at(lastFrame).atEdge(v.right + 1 - lastFrame, partial) : nullptr;
        const float gap = compact ? 58.f : 93.f;
        wchar_t buffer[96];
        for (int i = 0; i < 2; ++i) {
            const float x = 144 + i*gap;
            const int price = !book ? 0 : i ? book->ask : book->bid;
            const bool valid = book && (i ? book->has_ask() : book->has_bid());
            if (valid) swprintf_s(buffer, compact ? L"%.*f" : L"$%.*f", app.market.decimals(), price * app.market.tick_size());
            else wcscpy_s(buffer, L"—");
            if (!compact) label(i ? L"卖" : L"买", {x,0,x+21,49}, muted, Hint);
            label(buffer, {x+(compact ? 0 : 21),0,x+gap,49}, i ? rose : mint, wcslen(buffer) > (compact ? 6u : 8u) ? Hint : Number);
        }

        auto button = [&](Action id, const wchar_t* name, bool active) {
            auto b = l.buttons[id];
            if (b.right <= b.left) return;
            unsigned fg = active ? blue : (id <= Volume ? muted : text);
            unsigned bg = active ? 0x1b354e : 0x222c38;
            if (id == Pause && active) { fg = 0xf6c56b; bg = 0x403627; }
            if (hovered == id) bg = active ? 0x284865 : 0x344354;
            if (!app.enabled(id)) { fg = 0x647688; bg = 0x18212c; }
            box(b, bg, 4);
            if (!name) {
                icon(id, (b.left + b.right) / 2, fg, app.paused);
                return;
            }
            if (!compact || id >= Pause) {
                icon(id, b.left + (compact ? 16 : 19), fg, app.paused);
                b.left += 20;
            }
            label(name, b, fg);
        };
        button(Heat, L"热力图", v.showHeat);
        button(Trades, v.individual ? L"逐笔" : L"成交", v.showTrades);
        button(Quotes, L"报价", v.showQuotes);
        button(Volume, L"量柱", v.showVolume);
        button(ZoomOut, nullptr, false);
        button(ZoomIn, nullptr, false);
        button(Pause, replay && app.paused ? (app.finished() && (app.follow || !app.eventData()) ? L"重播" : L"播放") :
               app.paused ? L"继续" : L"暂停", app.paused);
        button(Latest, L"最新", app.follow && !app.inspecting);
        auto slider = [&](Action id, const wchar_t* name, float value) {
            const auto b = l.buttons[id];
            const float y = (b.top+b.bottom) * .5f, left = b.left + 6, right = b.right - 6;
            const float thumb = left + (right-left) * value;
            if (name) label(name, {b.left-44,b.top,b.left,b.bottom}, muted);
            if (id == Filter) {
                const float length = right - left;
                for (int i = 0; i < length; ++i)
                    box({left+i,y-2.5f,left+i+1,y+2.5f}, Chart::heatColor(i / (length - 1)));
            } else {
                line(left,y,right,y,0x43566c,3);
                line(left,y,thumb,y,blue,3);
            }
            rt->FillEllipse({{thumb,y},6.5f,6.5f}, color(panel));
            rt->FillEllipse({{thumb,y},5,5},color(hovered == id ? 0xffffff : text));
        };
        slider(Filter, L"过滤", v.heatFloor / .8f);
        slider(Bubbles, nullptr, (v.dotScale - .5f) / 1.5f);
        const auto style = l.buttons[DotStyle];
        box(style, hovered == DotStyle ? 0x284865 : 0x1b354e, 4);
        label(v.dots3D ? (compact ? L"3D" : L"气泡 3D") : (compact ? L"2D" : L"气泡 2D"),
              style, blue, Hint);

        unsigned signal = app.error ? rose : !replay && !app.connected ? muted :
            app.paused ? 0xf6c56b : app.follow && !app.inspecting ? mint : blue;
        rt->FillEllipse({{17,sy+14},3.5f,3.5f},color(signal));
        label(empty ? L"未订阅" : app.error ? L"发生错误" : app.loading ? L"载入中" :
              !replay && !app.connected ? L"已断开" :
              app.paused ? L"已暂停" : app.inspecting ? L"查看成交" :
              !app.follow ? L"历史浏览" : replay ? L"回放中" :
              book ? L"富途行情" : L"等待行情",
              {29,sy,98,sy+27}, signal, Hint, DWRITE_TEXT_ALIGNMENT_LEADING);
        if (book) {
            const auto depth = [](const auto& side, const Column::Sparse& extra) {
                return static_cast<int>(extra.size()) +
                    static_cast<int>(std::count_if(side.begin(), side.end(), [](float q) { return q > 0; }));
            };
            // TabStrip owns the hint area from x=408 when hovering over a tab.
            const double ms = app.width()/v.step * Market::interval_ms;
            const wchar_t* timing = book->detailed() ? L"富途接收顺序" : L"100 ms 快照";
            const double unit = ms >= 3600000 ? 3600000. : ms >= 60000 ? 60000. :
                                ms >= 1000 ? 1000. : ms >= 1 ? 1. : .001;
            const auto* name = ms >= 3600000 ? L"小时" : ms >= 60000 ? L"分钟" :
                               ms >= 1000 ? L"秒" : ms >= 1 ? L"ms" : L"μs";
            swprintf_s(buffer, L"%s · %.4g %s · 买%d档 卖%d档", timing, ms / unit, name,
                       depth(book->bids, book->extra_bids), depth(book->asks, book->extra_asks));
            label(buffer, {96,sy,407,sy+27}, muted, Hint, DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        const wchar_t* axisTip = w < 985 ?
            L"价格轴拖动/滚轮缩放   Shift+拖动纵移   右击选模式   双击/A 自适应" :
            L"价格轴拖动或滚轮缩放     Shift+拖动纵移     右击选择模式     双击价格轴或按 A 恢复自适应";
        const wchar_t* tip = book && w < 985 ? L"滚轮缩放    拖动平移    空格暂停" :
            !book || w < 1160 ? L"滚轮缩放     拖动平移     空格暂停     Home 回到最新" :
            w < 1340 ? L"滚轮缩放时间     拖动平移     右击价格轴选模式     A 自适应     空格暂停     Home 回到最新" :
            L"滚轮缩放时间     拖动平移     价格轴拖动或滚轮缩放     Shift+拖动纵移     右击选模式     双击轴或 A 自适应     空格暂停";
        if (app.saveFailed) tip = app.recordMessage.c_str();
        else if (app.error || app.loading) tip = app.notice.c_str();
        else if (book && app.timingMenuOpen) tip = L"方向键选择    Enter 确认    Esc 取消";
        else if (book && (hovered == Timing || hovered == Heat)) tip = L"H 或右击热力图调整粒度和刷新率";
        else if (book && app.priceMenuOpen) tip = L"↑ ↓ 选择价格轴模式     Enter 确认     Esc 取消";
        else if (hovered == OneStep) tip = L"逗号 , 后退    句号 . 前进";
        else if (book && hovered == Trades)
            tip = v.individual ? L"左击隐藏或显示气泡     右击或按 V 恢复同价合并" :
                                 L"左击隐藏或显示气泡     右击或按 V 逐笔核对成交";
        else if (book && (hovered == PriceMode || l.onAxis(v.mouseX,v.mouseY) ||
                          app.drag == Drag::Scale || app.drag == Drag::PricePan)) tip = axisTip;
        else if (replay && !app.notice.empty()) tip = app.notice.c_str();
        else if (hovered == AutoRecord) tip = app.autoRecordEnabled() ?
            L"关闭会保存所有自动录制文件，手动录制继续" :
            L"开启后补录所有实时标的的缓存，后续行情自动保存";
        else if (hovered == Record && app.automaticRecording())
            tip = L"仅停止当前标的的录制，重新连接时恢复自动录制";
        else if (hovered == Record && !app.recordMessage.empty()) tip = app.recordMessage.c_str();
        else if (hovered == Search) tip = L"Ctrl+K 搜索代码、中文名或英文名     可更改 OpenD 端口";
        else if (hovered == Connect && (empty || replay)) tip = L"选择美股并连接本机富途 OpenD";
        else if (hovered == Connect) {
            swprintf_s(buffer, L"%s US.%s   ·   127.0.0.1:%u", app.connected ? L"断开" : L"连接", app.futuCode.c_str(), app.port);
            tip = buffer;
        } else if (hovered == Record) tip = app.recording ? L"停止并保存 .ddr 录制" : L"从当前帧开始录制 .ddr 文件";
        else if (hovered == OpenFileAction) tip = L"Ctrl+O 打开 .ddr 录制文件";
        else if (hovered == Pause && app.source == Source::Futu) tip = L"暂停画面期间仍接收行情并继续录制";
        else if (v.crosshair && app.eventData()) tip = L"Z 放大事件     Ctrl+Z 返回     V 逐笔     Tab 切换重叠成交     空格暂停";
        else if (replay && (hovered == Seek || app.drag == Drag::Seek)) tip = L"单击或拖动跳转     松开定位到所选帧";
        else if (hovered == Filter || app.drag == Drag::Filter) {
            swprintf_s(buffer, L"隐藏挂单量低于 %ld 股的价位", v.heatThreshold(app.market.heat_scale()));
            tip = buffer;
        } else if (hovered == DotStyle && app.drag == Drag::None) {
            tip = v.dots3D ? L"点击或按 B 切换为 2D 平面气泡" : L"点击或按 B 切换为 3D 立体气泡";
        } else if (hovered == Bubbles || app.drag == Drag::Bubbles) {
            swprintf_s(buffer, L"成交气泡大小 %.0f%%", v.dotScale * 100);
            tip = buffer;
        } else if (l.onTime(v.mouseX,v.mouseY) || app.drag == Drag::Time) {
            tip = replay ? L"左右拖动缩放时间轴     Ctrl + Z 撤销     Ctrl + Y 重做" :
                           L"双击时间轴看全部     左右拖动缩放     Ctrl + Z 撤销";
        } else if (hovered == ZoomIn || hovered == ZoomOut) {
            tip = L"缩放时间轴     Ctrl + / Ctrl −";
        } else if (v.crosshair && hoverCount > 1) {
            tip = app.inspecting && app.follow ?
                L"Tab 下一组     Shift+Tab 上一组     移开恢复跟随     滚轮局部放大" :
                L"Tab 下一组     Shift+Tab 上一组     滚轮局部放大";
        } else if (v.crosshair && v.showTrades) {
            tip = v.individual ? L"逐笔核对     Tab 切换重叠成交     V 恢复合并     空格暂停" :
                                 L"悬停查看成交     V 逐笔核对     Tab 切换重叠气泡     空格暂停";
        }
        label(tip, {book ? 409.f : 96.f,sy,book ? l.buttons[Timing].left-8 : w-15,sy+27}, hoverCount > 1 ? blue : muted,
              Hint, DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (book) timing(app, hovered == Timing);
        if (book && app.priceMenuOpen) priceMenu(app);
        return S_OK;
    }
};

} // namespace bm
