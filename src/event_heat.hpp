#pragma once

// Included by chart.cpp after Frame. The raster is one texel per physical
// screen column, regardless of how wide a single 100 ms interval becomes.
class EventHeat {
    struct Key {
        ID2D1RenderTarget* target;
        const Market* market;
        const Column* first;
        const Column* last;
        Seq from, to;
        int through, intervalMs;
        std::size_t events;
        int low, high, shift, left, right;
        double end, step;
        float plotRight, dpi, scale, threshold;
        bool operator==(const Key&) const = default;
    };
    struct Run {
        int end;
        Color color;
    };

    Key key_{};
    ComPtr<ID2D1Bitmap> bitmap_;
    std::vector<Color> pixels_;
    std::vector<Seq> levels_;
    std::vector<Run> runs_;

    // Start independently at each closing book. This also handles a gap,
    // a partially played column or the first frame after a random seek.
    void closing(const Column& c, int low, int high) {
        std::fill(levels_.begin(), levels_.end(), 0);
        if (c.has_bid()) {
            const int end = std::min(Column::levels, c.bid - low + 1);
            for (int i = std::max(0, c.bid - high); i < end; ++i)
                levels_[high - c.bid + i] = static_cast<Seq>(c.bids[i]);
        }
        if (c.has_ask()) {
            const int end = std::min(Column::levels, high - c.ask + 1);
            for (int i = std::max(0, low - c.ask); i < end; ++i)
                levels_[high - c.ask - i] = static_cast<Seq>(c.asks[i]);
        }
        for (const auto* side : {&c.extra_bids, &c.extra_asks}) {
            if (side->empty() || side->front().first > high || side->back().first < low) continue;
            auto it = std::lower_bound(side->begin(), side->end(), low,
                [](const auto& level, int price) { return level.first < price; });
            for (; it != side->end() && it->first <= high; ++it)
                levels_[high - it->first] = static_cast<Seq>(it->second);
        }
    }

    void raster(const Frame& f, const Key& k, const HeatPalette& palette, int w, int h) {
        pixels_.resize(static_cast<std::size_t>(w) * h);
        levels_.resize(k.high - k.low + 1);
        const Color blank = palette(0);
        runs_.assign(h, Run{w, blank});
        const int group = 1 << k.shift;
        // Write each pixel once in contiguous horizontal runs. Multiple
        // changes sampled at the same x have zero intervening width.
        const auto flush = [&](int row, int edge) {
            auto& run = runs_[row];
            auto* line = pixels_.data() + static_cast<std::size_t>(row) * w;
            std::fill(line + edge, line + run.end, run.color);
            run.end = edge;
        };
        const auto publish = [&](int row, int edge) {
            const auto* start = levels_.data() + row * group;
            Seq peak = start[0];
            for (int j = 1; j < group; ++j) peak = std::max(peak, start[j]);
            const Color color = palette(static_cast<float>(peak));
            if (color != runs_[row].color) {
                flush(row, edge);
                runs_[row].color = color;
            }
        };

        // Work relative to the visible window to preserve sub-microsecond
        // positions even in late sessions. Exact event times are inclusive.
        constexpr Seq duration = Column::durationNs;
        const double rightNs = (k.end - k.from + 1.) * duration;
        const double nsPerDip = duration / k.step;
        const Seq until = (k.to - k.from) * duration + k.through;
        Seq current = -1;
        std::size_t events = 0;
        int changes = 0;
        for (int x = w - 1; x >= 0; --x) {
            const double dip = (k.left + x + .5) * 96. / k.dpi;
            const auto t = static_cast<Seq>(std::floor(rightNs + (dip - k.plotRight) * nsPerDip + .001));
            if (t >= until) continue;
            if (t < 0) {
                for (int y = 0; y < h; ++y) {
                    flush(y, x + 1);
                    runs_[y].color = blank;
                }
                break;
            }
            const auto [index, ns] = f.heatSample(k.from + t / duration, static_cast<int>(t % duration));
            const auto& c = k.market->at(index);
            const bool fresh = index != current;
            if (fresh) {
                current = index;
                closing(c, k.low, k.high);
                events = c.events.size();
                changes = static_cast<int>(c.changes.size());
            }
            // Rewind only events strictly later than the sample time. Equal
            // timestamps retain their final book, including side switches.
            while (events && c.events[events - 1].offsetNs > ns) --events;
            const int stop = c.changeEnd(events);
            while (changes > stop) {
                const auto& d = c.changes[--changes];
                if (d.price < k.low || d.price > k.high) continue;
                const int pos = k.high - d.price;
                levels_[pos] += d.before - d.after;
                if (!fresh) publish(pos >> k.shift, x + 1);
            }
            if (fresh) for (int y = 0; y < h; ++y) publish(y, x + 1);
        }
        for (int y = 0; y < h; ++y) flush(y, 0);
    }

public:
    bool draw(ID2D1RenderTarget* target, const Frame& f,
              const HeatPalette& palette, int shift) {
        float dpi = 96, dpiY = 96;
        target->GetDpi(&dpi, &dpiY);
        const auto edge = [dpi](float x) { return static_cast<int>(std::ceil(x * (dpi / 96.) - .5)); };
        const int left = edge(f.plot.left), right = edge(f.plot.right);
        const int mask = (1 << shift) - 1;
        const int low = std::max(0, f.low) & ~mask, high = f.high | mask;
        const int w = right - left, h = (high - low + 1) >> shift;
        if (w <= 0 || h <= 0) return true;
        if (static_cast<UINT>(std::max(w,h)) > target->GetMaximumBitmapSize() ||
            static_cast<Seq>(w) * h > 32 * 1024 * 1024) return false;
        const auto& tail = f.market.at(f.last);
        const Key next{target, &f.market, &f.market.at(f.first), &tail, f.first, f.last,
                       tail.throughNs, f.v.heatIntervalMs, tail.events.size(), low, high, shift, left, right,
                       f.v.right, f.v.step, f.plot.right, dpi, palette.scale, palette.threshold};
        if (!bitmap_ || key_ != next) {
            raster(f, next, palette, w, h);
            const auto size = D2D1::SizeU(static_cast<UINT>(w), static_cast<UINT>(h));
            const auto old = bitmap_ ? bitmap_->GetPixelSize() : D2D1::SizeU();
            if (key_.target != target || old.width != size.width || old.height != size.height) {
                bitmap_.Reset();
                const auto props = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f);
                if (FAILED(target->CreateBitmap(size, props, &bitmap_))) return false;
            }
            if (FAILED(bitmap_->CopyFromMemory(nullptr, pixels_.data(), static_cast<UINT>(w) * sizeof(Color)))) {
                bitmap_.Reset();
                return false;
            }
            key_ = next;
        }
        const float half = static_cast<float>(f.v.row * .5);
        const Rect dst{left * 96.f / dpi, f.y(high) - half, right * 96.f / dpi, f.y(low) + half};
        target->DrawBitmap(bitmap_.Get(), dst, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        return true;
    }
};
