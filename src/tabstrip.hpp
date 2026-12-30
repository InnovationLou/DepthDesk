#pragma once

#include "tabs.hpp"
#include "toolbar.hpp"

namespace bm {

struct TabHit {
    enum Action { None, Select, Close, Add, Prev, Next, Settings };
    Action action = None;
    int index = -1;
};

// Hit boxes and drawing share the same DIP geometry. Keep the active tab
// visible when the list is longer than the available horizontal space.
class TabStrip {
    static constexpr float top = Layout::tabTop, bottom = Layout::chartTop;
    int first_ = 0, visible_ = 0;
    float cell_ = 0;
    D2D1_RECT_F plus_{}, prev_{}, next_{}, settings_{}, start_{};
    static bool inside(D2D1_RECT_F b, float x, float y) {
        return x >= b.left && y >= b.top && x < b.right && y < b.bottom;
    }
    D2D1_RECT_F slot(int offset) const {
        const float x = 10.f + offset * cell_;
        return {x, top + 4, x + cell_ - 2, bottom};
    }
    static D2D1_RECT_F closeBox(D2D1_RECT_F tab) {
        return {tab.right - 24, top + 9, tab.right - 3, bottom - 5};
    }
    static void plus(Toolbar& ui, float x, float y, unsigned color) {
        ui.line(x - 5,y,x + 5,y,color,1.6f);
        ui.line(x,y - 5,x,y + 5,color,1.6f);
    }
    void emptyPage(Toolbar& ui, bool hover) const {
        const float x = (start_.left + start_.right) / 2, y = start_.top;
        const unsigned bars[] = {0x326ca1, 0x529add, 0x83c7ff, 0x529add, 0x326ca1};
        constexpr float lengths[] = {6, 12, 18, 10, 6};
        for (int i = 0; i < 5; ++i) {
            const float d = x + (i - 2) * 8;
            ui.box({d-2,y-91-lengths[i],d+2,y-91+lengths[i]}, bars[i], 2);
        }
        ui.label(L"添加美股标的", {x-200,y-67,x+200,y-39}, 0xe7eff9, Toolbar::Symbol);
        ui.label(L"订阅富途行情，或按 Ctrl+O 打开本地回放",
                 {x-245,y-39,x+245,y-12}, Toolbar::muted);
        ui.box(start_, hover ? 0x3585ce : 0x206baf, 6);
        plus(ui,x-68,y+19,0xffffff);
        ui.label(L"添加订阅", {x-59,y,x+13,y+38}, 0xffffff);
        ui.label(L"Ctrl+K", {x+20,y,x+78,y+38}, 0xd4e9ff, Toolbar::Hint);
    }
public:
    void layout(D2D1_RECT_F bounds, int count, int active) {
        const float w = bounds.right;
        settings_ = {w-109,top+4,w-10,bottom-4};
        next_ = prev_ = start_ = {};
        float right = settings_.left - 8;
        if (count > 1) {
            next_ = {right-28,top+5,right,bottom-5};
            prev_ = {right-58,top+5,right-30,bottom-5};
            right -= 65;
        }
        const float space = std::max(104.f, right - 50.f);
        visible_ = std::min(count, static_cast<int>(space / 104.f));
        first_ = !visible_ ? 0 : std::clamp(first_, std::max(0, active - visible_ + 1),
                                                          std::min(active, count - visible_));
        cell_ = std::min(162.f, std::floor(space / std::max(1,visible_)));
        const float x = 12.f + visible_ * cell_;
        plus_ = {x, top+5, x+(count ? 30 : 109), bottom-5};
        if (count == 0) {
            const float y = (bounds.top + bounds.bottom) / 2 + 34;
            start_ = {w/2-91,y,w/2+91,y+38};
        }
    }
    [[nodiscard]] TabHit hit(float x, float y) const {
        if (inside(start_,x,y) || inside(plus_,x,y)) return {TabHit::Add};
        if (y < top || y >= bottom) return {};
        if (inside(settings_,x,y)) return {TabHit::Settings};
        if (inside(next_,x,y)) return {TabHit::Next};
        if (inside(prev_,x,y)) return {TabHit::Prev};
        for (int i = 0; i < visible_; ++i) {
            const auto tab = slot(i);
            if (inside(tab,x,y))
                return {inside(closeBox(tab),x,y) ? TabHit::Close : TabHit::Select, i + first_};
        }
        return {};
    }
    void draw(Toolbar& ui, const Tabs& tabs) {
        const auto& app = tabs.active();
        const auto bounds = app.layout.bounds;
        layout(bounds, tabs.count(), tabs.activeIndex());
        const auto hover = hit(app.view.mouseX,app.view.mouseY);
        constexpr unsigned muted = Toolbar::muted, blue = Toolbar::blue;
        constexpr float cy = top + 18.f;
        ui.box({0,top,bounds.right,bottom},0x0e1621);
        ui.line(0,bottom-.5f,bounds.right,bottom-.5f,0x29394b);
        for (int i = 0; i < visible_; ++i) {
            const int index = first_ + i;
            const Session& s = tabs.at(index);
            const bool active = index == tabs.activeIndex(), hot = index == hover.index;
            const bool rec = s.recording || s.saving;
            const bool replay = s.source == Source::Replay;
            const auto tab = slot(i), close = closeBox(tab);
            const auto x = tab.left, r = tab.right;
            const auto color = active ? 0x1b334b : hot ? 0x202f40 : 0x151f2b;
            ui.box(tab, color, 5);
            ui.box({x,bottom-6,r,bottom},color);
            if (active) ui.box({x,bottom-2,r,bottom},blue);
            const unsigned signal = s.error || s.saveFailed || rec ? Toolbar::rose :
                replay ? blue : !s.connected ? muted :
                s.hasData() ? Toolbar::mint : 0xf2b85f;
            ui.rt->FillEllipse({{x+13,cy+2},3.5f,3.5f},ui.color(signal));
            if (rec) ui.rt->DrawEllipse({{x+13,cy+2},5.5f,5.5f},ui.color(signal));
            const wchar_t* suffix = s.saveFailed ? L"失败" : s.saving ? L"保存" :
                s.recording ? L"录制" : s.error ? L"错误" : replay ? L"回放" :
                !s.connected ? L"断开" : !s.hasData() ? L"等待" : L"富途";
            const bool full = cell_ >= 135.f;
            const size_t limit = full ? (cell_ >= 155 ? 8 : 6) : 5;
            const auto title = s.symbol.size() > limit ? s.symbol.substr(0,limit-2) + L"…" + s.symbol.back() : s.symbol;
            ui.label(title.c_str(), {x+24,top+4,close.left-(full ? 38 : 0),bottom},
                     active ? 0xf0f6ff : 0xc7d5e4,Toolbar::TabTitle,DWRITE_TEXT_ALIGNMENT_LEADING);
            if (full) ui.label(suffix,{close.left-40,top+4,close.left,bottom},
                               rec || s.error || s.saveFailed ? signal : muted,Toolbar::Hint);
            const float cx = (close.left+close.right)*.5f;
            const bool closeHot = hot && hover.action == TabHit::Close;
            if (closeHot) ui.box(close,0x3a5067,4);
            const auto ink = closeHot ? 0xffffff : muted;
            ui.line(cx-3.5f,cy-1.5f,cx+3.5f,cy+5.5f,ink,1.3f);
            ui.line(cx-3.5f,cy+5.5f,cx+3.5f,cy-1.5f,ink,1.3f);
        }
        if (!tabs.count()) emptyPage(ui,inside(start_,app.view.mouseX,app.view.mouseY));
        ui.box(plus_,hover.action == TabHit::Add ? 0x284763 : 0x192b3c,5);
        plus(ui,plus_.left+15,cy,blue);
        if (!tabs.count()) ui.label(L"添加订阅",{plus_.left+23,top,plus_.right-5,bottom},blue);
        if (tabs.count() > 1) {
            auto arrow = [&](D2D1_RECT_F b, bool hot, float sign) {
                if (hot) ui.box(b,0x24374a,4);
                const float x = b.left + 14;
                ui.line(x-2*sign,cy-4,x+2*sign,cy,hot?blue:muted,1.5f);
                ui.line(x+2*sign,cy,x-2*sign,cy+4,hot?blue:muted,1.5f);
            };
            arrow(prev_,hover.action == TabHit::Prev,-1);
            arrow(next_,hover.action == TabHit::Next,1);
        }
        const bool hot = hover.action == TabHit::Settings;
        const float x = settings_.left + 12;
        if (hot) ui.box(settings_,0x223449,4);
        const auto ink = hot ? blue : 0xb2c4d9;
        ui.line(x-15,cy-8,x-15,cy+8,0x314256);
        ui.rt->DrawRoundedRectangle(D2D1::RoundedRect({x,cy-4,x+15,cy+6},1.7f,1.7f),ui.color(ink),1.3f);
        ui.line(x,cy-4,x,cy-6,ink,1.2f);
        ui.line(x,cy-6,x+6,cy-6,ink,1.2f);
        ui.line(x+6,cy-6,x+8,cy-4,ink,1.2f);
        ui.label(L"目录设置",{x+21,top,settings_.right-5,bottom},ink,Toolbar::Hint);
        const wchar_t* hint = nullptr;
        std::wstring detail;
        if (hover.index >= 0) {
            const auto& s = tabs.at(hover.index);
            detail = (s.source == Source::Futu ? L"US." : L"") + s.symbol + L"    ";
            if (hover.action == TabHit::Close) detail += L"关闭标签    Ctrl+W";
            else if (s.saveFailed) detail += s.recordMessage;
            else if (s.recording || s.saving) {
                detail += s.saving ? L"正在保存" : s.automaticRecording() ? L"自动录制中" : L"正在录制";
                detail += L"    " + s.recordingPath().filename().wstring();
            }
            else if (s.source == Source::Replay) detail += s.fileName;
            else detail += s.notice;
            hint = detail.c_str();
        } else if (hover.action == TabHit::Add) hint = L"添加富途订阅    Ctrl+T 或 Ctrl+K";
        else if (hover.action == TabHit::Settings) hint = L"选择录制和回放的默认目录    Ctrl+,";
        else if (hover.action != TabHit::None) hint = L"Ctrl+Tab 下一个    Ctrl+Shift+Tab 上一个    滚轮切换";
        if (hint) {
            ui.box({408,bounds.bottom+1,bounds.right,bounds.bottom+27},Toolbar::panel);
            ui.label(hint,{410,bounds.bottom,bounds.right-15,bounds.bottom+27},blue,
                     Toolbar::Hint,DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    }
};
} // namespace bm
