// Standalone Release benchmark. No network, windows, OpenD, or user settings.
// Time only Tabs::tick on the caller. This excludes data generation, drawing,
// waiting for the wall clock and the final background flush. The "cols/s"
// figure is a throughput estimate for this path, not disk or network speed.
#include "tabs.hpp"
#include "replay.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using namespace bm;
namespace fs = std::filesystem;

constexpr int streamCount = 8;
constexpr int prints = 24;
constexpr int recordTicks = 512;
constexpr int basePort = 11111;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Scratch {
    fs::path dir = fs::temp_directory_path() /
        (L"DepthDesk-queue-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(Clock::now().time_since_epoch().count()));
    Scratch() { require(fs::create_directory(dir), "Could not create private scratch directory"); }
    ~Scratch() {
        std::error_code error;
        for (int i = 0; i < streamCount; ++i) fs::remove(file(i), error);
        fs::remove(dir, error);
    }
    fs::path file(int i) const { return dir / ("record_" + std::to_string(i) + ".ddr"); }
};

// Exactly 192 levels on each side, of which 64 are sparse. Supply complete
// bursts before starting the timer to avoid scheduler-dependent network I/O.
struct Stream {
    std::mutex gate;
    std::deque<Column> data;
    int sequence = 0;
    bool running = false;

    void push(int count, int bid) {
        std::lock_guard lock(gate);
        require(running, "Pushing to inactive feed");
        while (count--) {
            Column c;
            c.timestamp_ms = 1767605400000LL + sequence++ * 100LL;
            c.bid = bid;
            c.ask = bid + 1;
            for (int i = 0; i < Column::levels; ++i) {
                c.bids[i] = static_cast<float>(30 + i);
                c.asks[i] = static_cast<float>(40 + i);
            }
            c.extra_bids.reserve(64);
            c.extra_asks.reserve(64);
            for (int i = 0; i < 64; ++i) {
                c.extra_bids.emplace_back(bid - 191 + i, 80.f);
                c.extra_asks.emplace_back(bid + 129 + i, 70.f);
            }
            c.trades.reserve(prints);
            for (int i = 0; i < prints; ++i)
                c.trades.push_back({bid + i % 2, i + 1, i % 2 != 0, i % 7 == 0});
            Market::validate(c); // Same validation boundary as the OpenD worker.
            data.push_back(std::move(c));
        }
    }
};
Stream streams[streamCount];
} // namespace

namespace bm {
struct FutuFeed::Impl { Stream* stream = nullptr; };
FutuFeed::FutuFeed() : impl_(std::make_unique<Impl>()) {}
FutuFeed::~FutuFeed() { stop(); }
void FutuFeed::start(std::string, unsigned short port) {
    require(port >= basePort && port < basePort + streamCount, "Invalid test port");
    auto& s = streams[port - basePort];
    impl_->stream = &s;
    std::lock_guard lock(s.gate);
    s.data.clear();
    s.sequence = 0;
    s.running = true;
}
void FutuFeed::stop() {
    if (auto* s = impl_->stream) {
        std::lock_guard lock(s->gate);
        s->running = false;
    }
}
bool FutuFeed::pop(Column& out, bool) {
    auto& s = *impl_->stream;
    std::lock_guard lock(s.gate);
    if (s.data.empty()) return false;
    out = std::move(s.data.front());
    s.data.pop_front();
    return true;
}
FutuStatus FutuFeed::status() const {
    auto& s = *impl_->stream;
    std::lock_guard lock(s.gate);
    return {FutuState::Live, "富途推送 · 买 192 档 · 卖 192 档"};
}
} // namespace bm

namespace {
int price(int i) { return 14000 + 100 * i; }

void verify(const Market& m, int i, int count) {
    require(m.last() + 1 == count && count > 0, "Incorrect frame count");
    const auto& last = m.at(m.last());
    require(last.trades.size() == prints && last.depth(price(i) - 191) == 80.f &&
            last.depth(price(i) + 192) == 70.f, "Trades or sparse depth lost");
    std::int64_t buys = 0, sells = 0, neutral = 0;
    for (int k = 0; k < prints; ++k) {
        if (k % 7 == 0) neutral += k + 1;
        else (k % 2 ? buys : sells) += k + 1;
    }
    require(m.session_volume(price(i), false) == sells * count &&
            m.session_volume(price(i) + 1, true) == buys * count &&
            m.session_neutral_volume(price(i)) + m.session_neutral_volume(price(i) + 1) == neutral * count,
            "Buy, sell or neutral volume mismatch");
}

struct Stats {
    std::vector<double> us;
    int repaint = 0;

    void call(Tabs& tabs) {
        const auto start = Clock::now();
        const bool changed = tabs.tick(100);
        const auto stop = Clock::now();
        us.push_back(std::chrono::duration<double, std::micro>(stop - start).count());
        repaint += changed;
    }
    void show(const char* label, int total) {
        std::sort(us.begin(), us.end());
        const double sum = std::accumulate(us.begin(), us.end(), 0.);
        std::cout << label << " frames=" << total << " samples=" << us.size()
                  << " repaint=" << repaint << " median_us=" << us[us.size() / 2]
                  << " p95_us=" << us[(us.size() * 95 - 1) / 100]
                  << " tick_cols_per_s=" << total * 1000000. / sum << '\n';
    }
};

template<class Predicate>
void waitFor(Tabs& tabs, Predicate pending) {
    const auto deadline = Clock::now() + 30s;
    while (pending()) {
        require(Clock::now() < deadline, "Background I/O did not complete");
        tabs.tick(0);
        std::this_thread::yield();
    }
}

void finish(Tabs& tabs) {
    tabs.shutdown();
    waitFor(tabs, [&]{ return tabs.anySaving(); });
    require(tabs.takeError().empty(), "Failed to flush recording");
}

void exercise(const char* label, int num, int ticks, int batch, bool inactiveOnly,
              const Scratch* scratch = nullptr) {
    Tabs tabs(false);
    for (int i = 0; i < num; ++i)
        tabs.connect(L"T" + std::to_wstring(i), static_cast<unsigned short>(basePort + i));
    auto supply = [&](int count, int activeStreams) {
        for (int i = 0; i < activeStreams; ++i) streams[i].push(count, price(i));
    };
    supply(1, num);
    const auto start = Clock::now();
    tabs.tick(100);
    const auto cold = Clock::now() - start;
    std::cout << label << " cold_us=" << std::chrono::duration<double, std::micro>(cold).count() << '\n';
    for (int i = 0; i < 20; ++i) {
        supply(1, num);
        tabs.tick(100);
    }
    if (scratch) {
        for (int i = 0; i < num; ++i) {
            tabs.switchTo(i);
            tabs.record(scratch->file(i));
        }
    }
    Stats stats;
    const int activeStreams = inactiveOnly ? num - 1 : num;
    for (int i = 0; i < ticks; ++i) {
        supply(batch, activeStreams);
        stats.call(tabs);
    }
    stats.show(label, ticks * batch * activeStreams);
    for (int i = 0; i < num; ++i)
        verify(tabs.at(i).market, i, 21 + (i < activeStreams ? ticks * batch : 0));
    finish(tabs);
    if (scratch) {
        for (int i = 0; i < num; ++i) {
            Replay replay;
            replay.open(scratch->file(i));
            require(replay.size() == ticks * batch + 1, "Saved file length mismatch");
            Market market;
            replay.seek(market, replay.size() - 1);
            verify(market, i, ticks * batch + 1);
        }
    }
}

void playback(const Scratch& scratch) {
    Tabs tabs(false);
    tabs.openReplay(scratch.file(0));
    auto& s = tabs.active();
    waitFor(tabs, [&]{ return s.loading; });
    require(!s.error && s.total == recordTicks + 1, "Replay initialization failed");
    s.rate = 16;
    Stats stats;
    const auto deadline = Clock::now() + 30s;
    for (int i = 0; s.market.last() + 1 < s.total; ++i) {
        require(!s.error && Clock::now() < deadline, "Replay stalled");
        if (i < recordTicks / 16) std::this_thread::sleep_for(2ms); // Let prefetch run.
        else std::this_thread::yield();
        stats.call(tabs);
    }
    verify(s.market, 0, recordTicks + 1);
    stats.show("replay16", recordTicks);
    finish(tabs);
}
} // namespace

int main() {
    try {
        std::cout << std::fixed << std::setprecision(3)
                  << "Caller tick only. Drawing, source generation and final disk flush excluded.\n";
        for (int run = 0; run < 5; ++run) {
            const Scratch scratch;
            std::cout << "round=" << run << '\n';
            exercise("idle8", 8, 3000, 0, false);
            exercise("live8", 8, 1700, 1, false);
            exercise("inactive7", 8, 1500, 1, true);
            exercise("burst8x16", 8, 260, 16, false);
            exercise("record4", 4, recordTicks, 1, false, &scratch);
            playback(scratch);
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
