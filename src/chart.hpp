#pragma once

#include <d2d1.h>
#include <dwrite.h>
#include <memory>

namespace bm {

class Market;

enum class AxisMode { Fit, Bbo, Trades, Last, Manual };
inline const wchar_t* axisTitle(AxisMode mode) {
    constexpr const wchar_t* titles[] = {L"自适应", L"买卖一", L"成交区", L"最新价", L"手动"};
    return titles[static_cast<int>(mode)];
}

struct View {
    double right = 0.0;   // Absolute column at the plot's right edge
    double step = 1.0;    // DIPs per 100 ms
    double center = 0.0;  // Price in ticks at the vertical midpoint
    double row = 10.0;    // DIPs per tick
    float mouseX = -1.f;
    float mouseY = -1.f;
    bool crosshair = false;
    bool showHeat = true;
    int heatIntervalMs = 0; // 0 = event timing. Other values sample the closing book.
    bool showTrades = true;
    bool individual = false;  // One dot per print, with exchange coordinates if available.
    bool showQuotes = true;
    bool showVolume = true;
    float heatFloor = 0.f; // 0..0.8 of Market::heat_scale()
    long heatThreshold(float scale) const; // First eligible whole-share size.
    float dotScale = 1.f;  // 0.5..2.0 bubble radius multiplier
    int hoverCycle = 0;    // Relative selection among trades hit by the cursor.
    bool dots3D = true;
    AxisMode axisMode = AxisMode::Fit;
};

class Chart {
public:
    Chart();
    ~Chart();
    Chart(const Chart&) = delete;
    Chart& operator=(const Chart&) = delete;

    // All coordinates are in DIPs. plot is the heatmap area only.
    static constexpr float timelineHeight = 24.f;
    static constexpr float priceWidth = 68.f;
    static unsigned heatColor(float level);
    static D2D1_RECT_F plot(D2D1_RECT_F bounds, const View& view);
    void draw(ID2D1RenderTarget* target, IDWriteFactory* write, D2D1_RECT_F bounds,
              const Market& market, const View& view);
    int hoverCount() const; // Hit count at the last draw; zero without a hovered bubble.
    double hoverTime() const;
    void reset();  // Release device-dependent resources before replacing the target.

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bm
