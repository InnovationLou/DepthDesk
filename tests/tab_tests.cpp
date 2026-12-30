#include "tabs.hpp"
#include "replay.hpp"
#include "mock_futu.hpp"

#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
using bm::Tabs;
using bm::Source;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
template<class Action>
void rejects(Action action) {
    try { action(); }
    catch (const std::exception&) { return; }
    throw std::runtime_error("Invalid operation accepted");
}

struct Scratch {
    fs::path dir = fs::temp_directory_path() /
        ("DepthDesk-tabs-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
    fs::path config = dir / L"配置" / L"subscriptions.txt";
    fs::path apple = dir / "aapl.ddr";
    fs::path nvda = dir / "nvda.ddr";
    fs::path autoDir = dir / L"自动录制";
    Scratch() {
        require(fs::create_directory(dir), "Unable to create test directory");
        bm::Recorder sample;
        sample.startNew(nvda, "US.NVDA");
        bm::Column c;
        c.bid = 14000;
        c.ask = 14001;
        c.bids[0] = c.asks[0] = 100;
        for (int i = 0; i <= 10; ++i) {
            c.timestamp_ms = 1767605400000LL + i * bm::Market::interval_ms;
            if (i == 0) c.trades.push_back({14000, 10, true});
            if (i == 10) c.trades.push_back({14100, 5, false});
            sample.write(c);
            c.trades.clear();
        }
        sample.stop();
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(autoDir, ec);
        for (const auto& path : {apple, nvda, config, config.parent_path(), dir})
            fs::remove(path, ec);
    }
};

template<class Ready>
void waitFor(Tabs& tabs, Ready ready) {
    const auto timeout = std::chrono::steady_clock::now() + 10s;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= timeout) throw std::runtime_error("Timed out waiting for tab");
        tabs.tick(0);
        std::this_thread::sleep_for(1ms);
    }
}

void finish(Tabs& tabs) {
    tabs.shutdown();
    waitFor(tabs, [&] { return !tabs.anySaving(); });
}

void blank(const Tabs& tabs) {
    const auto& s = tabs.active();
    require(tabs.count() == 0 && tabs.activeIndex() == -1 && s.symbol.empty() &&
            s.futuCode.empty() && s.source == Source::Futu && !s.hasData() && !s.connected,
            "No subscriptions must show an empty workspace");
}

void check_first_run() {
    Scratch temp;
    const int before = starts;
    bm::Session idle;
    idle.tick(500);
    require(idle.source == Source::Futu && !idle.connected && !idle.hasData() &&
            idle.symbol.empty() && idle.futuCode.empty() && !idle.canRecord(),
            "A default session must wait for a real subscription or a replay");
    {
        Tabs tabs(temp.config);
        tabs.restore();
        tabs.tick(250);
        blank(tabs);
        tabs.openReplay(temp.nvda);
        waitFor(tabs, [&] { return !tabs.active().loading; });
        require(tabs.count() == 1 && tabs.active().source == Source::Replay && !tabs.active().error,
                "Explicit replay failed to open in its own tab");
        require(!tabs.active().canRecord(), "File playback cannot masquerade as live data");
        tabs.active().seekTo(2);
        waitFor(tabs, [&] { return !tabs.active().loading; });
        tabs.active().previousEvent();
        waitFor(tabs, [&] { return !tabs.active().loading; });
        require(tabs.active().paused && tabs.active().market.last() == 1,
                "A snapshot-only recording should rewind by one interval");
        rejects([&] { tabs.record(temp.nvda); });
        finish(tabs);
    }
    Tabs reopened(temp.config);
    reopened.restore();
    blank(reopened);
    require(starts == before, "Offline tabs must not restore as live connections");
}

void check_restore() {
    Scratch temp;
    {
        Tabs tabs(temp.config);
        tabs.restore();
        tabs.connect(L"MSFT", 11111);
        tabs.connect(L"us.aapl", 11112);
        tabs.connect(L"QQQ", 22222);
        tabs.switchTo(1);
        tabs.openReplay(temp.nvda);
        finish(tabs);
        require(tabs.takeError().empty(), "Failed to save subscriptions");
        require(fs::exists(temp.config), "Missing saved subscriptions");
        for (const auto& entry : fs::directory_iterator(temp.config.parent_path()))
            require(entry.path() == temp.config, "Atomic save leaked a temporary file");
    }
    {
        Tabs tabs(temp.config);
        const int before = starts;
        tabs.restore();
        tabs.restore();
        require(tabs.count() == 3 && tabs.activeIndex() == 1 && tabs.active().symbol == L"AAPL" &&
                tabs.active().port == 11112 && tabs.at(0).symbol == L"MSFT" &&
                tabs.at(2).symbol == L"QQQ" && tabs.at(2).port == 22222,
                "Live order, selected symbol or per-symbol port did not survive restart");
        require(starts == before + 1 && tabs.active().connected, "Active symbol must connect first");
        tabs.switchTo(2);
        require(starts == before + 2 && tabs.active().connected, "Selected pending subscription was deferred");
        tabs.tick(100);
        require(starts == before + 3 && tabs.at(0).hasData(), "Background subscriptions did not start");
        tabs.at(1).disconnect();
        tabs.switchTo(1);
        require(!tabs.active().connected && starts == before + 3, "Switching silently reconnected the feed");
        tabs.connect(L"AAPL", 11112);
        require(starts == before + 4 && tabs.count() == 3, "Reconnect duplicated a symbol");
        tabs.openReplay(temp.nvda);
        waitFor(tabs, [&] { return !tabs.active().loading; });
        tabs.close(1);
        tabs.close(0);
        tabs.close(0);
        require(tabs.count() == 1 && tabs.active().source == Source::Replay, "Wrong tab after closing subscriptions");
        finish(tabs);
    }
    Tabs empty(temp.config);
    empty.restore();
    blank(empty);
    require(empty.active().port == 22222, "Last selected port was lost when the last symbol closed");
}

void check_independent_recordings() {
    Scratch temp;
    fs::create_directory(temp.autoDir);
    const auto nvda = temp.autoDir / "nvda.ddr";
    Tabs tabs(temp.config);
    tabs.connect(L"AAPL", 11111);
    tabs.connect(L"NVDA", 11111);
    const auto before = starts.load();
    tabs.tick(100);
    auto* apple = &tabs.at(0);
    apple->view.step = 3.5;
    tabs.connect(L" US.aapl ", 11111);
    require(&tabs.active() == apple && tabs.active().view.step == 3.5 && tabs.count() == 2 &&
            starts == before, "A duplicate subscription lost the chart state");
    tabs.record(temp.apple);
    tabs.switchTo(1);
    rejects([&] { tabs.record(temp.apple); });
    rejects([&] { tabs.openReplay(temp.apple); });
    tabs.record(nvda);
    tabs.tick(100);
    require(apple->market.last() == 1 && tabs.active().market.last() == 1 &&
            apple->recording && tabs.active().recording && tabs.anyRecording(), "Background feed did not advance");
    tabs.close(0);
    require(tabs.activeIndex() == 0 && tabs.active().symbol == L"NVDA" && tabs.active().recording,
            "Closing an inactive tab stopped the foreground recording");
    finish(tabs);
    require(tabs.takeError().empty() && !tabs.anyRecording(), "A closing writer reported an error");
    bm::Replay playback;
    bm::Market market;
    for (bool first : {true, false}) {
        playback.open(first ? temp.apple : nvda);
        require(playback.size() == 4 && playback.symbol() == (first ? "US.AAPL" : "US.NVDA"),
                "Wrong symbol or missing final feed interval");
        playback.seek(market, 3);
        require(market.at(3).bid == (first ? 19000 : 14000), "Crossed recordings");
    }
    Tabs reopened(temp.config);
    reopened.restore();
    require(reopened.count() == 1 && reopened.active().symbol == L"NVDA",
            "Exiting cleared the remaining live tab");
    reopened.close(0);
    blank(reopened);
    finish(reopened);
}

void check_errors() {
    Scratch temp;
    fs::create_directory(temp.config.parent_path());
    std::ofstream(temp.config) << "DepthDesk/1\nport=11111\nactive=NVDA\nNVDA 11111\nBAD/UP 65536\n";
    Tabs tabs(temp.config);
    const int before = starts;
    tabs.restore();
    blank(tabs);
    require(!tabs.takeError().empty() && starts == before, "Malformed preferences caused partial subscriptions");
    rejects([&] { tabs.connect(L"BAD/CODE", 11111); });
    rejects([&] { tabs.connect(L"AAPL", 0); });
    tabs.connect(L"NVDA", 11111);
    tabs.tick(0);
    const auto priorSize = fs::file_size(temp.nvda);
    tabs.record(temp.nvda);
    waitFor(tabs, [&] { return tabs.active().saveFailed; });
    require(!tabs.takeError().empty() && fs::file_size(temp.nvda) == priorSize,
            "Manual recording overwrote a pre-existing replay");
    tabs.record(temp.dir / "missing" / "record.ddr");
    finish(tabs);
    require(!tabs.takeError().empty(), "Closing a tab swallowed the recorder failure");
}

void check_background_updates() {
    Scratch temp;
    Tabs tabs(false);
    tabs.connect(L"AAPL", 11111);
    tabs.connect(L"NVDA", 11111);
    tabs.active().disconnect();
    require(tabs.tick(100), "First hidden quote did not update the tab signal");
    auto& hidden = tabs.at(0);
    require(hidden.hasData(), "Hidden tab missed the first frame");
    const auto initial = hidden.market.last();
    hidden.record(temp.apple);
    for (int i = 0; i < 64; ++i)
        require(!tabs.tick(100), "Only hidden prices changed but the active chart was marked dirty");
    require(hidden.market.last() == initial + 64 && hidden.recording,
            "Inactive feed or its recording stalled");
    hidden.stopRecording(); // Drain the extra frame prepared by mock status().
    bool refreshed = false;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (hidden.saving) {
        require(std::chrono::steady_clock::now() < deadline, "Background save timed out");
        refreshed |= tabs.tick(0);
        std::this_thread::sleep_for(1ms);
    }
    require(refreshed && !hidden.saveFailed, "Save completion did not update the tab signal");
    tabs.openReplay(temp.apple);
    waitFor(tabs, [&] { return !tabs.active().loading; });
    require(!tabs.active().error && tabs.active().total == 66, "Saved recording lost buffered frames");
    tabs.switchTo(1);
    auto& replay = tabs.at(2);
    replay.rate = 16;
    for (int i = 0; i < 1000 && !replay.paused; ++i) {
        require(!tabs.tick(100), "Hidden playback repeatedly invalidated the foreground chart");
        std::this_thread::sleep_for(1ms);
    }
    require(replay.market.last() == 65 && replay.paused &&
            replay.market.session_volume(19000, true) == 660,
            "Hidden playback dropped, duplicated or reordered frames");
    tabs.switchTo(0);
    require(tabs.tick(100), "Active tab prices stopped causing repaints");
    finish(tabs);
}

void check_live_history() {
    Tabs tabs(false);
    tabs.connect(L"AAPL", 11111);
    tabs.connect(L"NVDA", 11111);
    tabs.active().disconnect();
    // The mock publishes exactly one 100 ms frame per tick, even in the background.
    constexpr int frames = 31 * 60 * 1000 / bm::Market::interval_ms;
    for (int i = 0; i < frames; ++i) tabs.tick(bm::Market::interval_ms);

    tabs.switchTo(0);
    auto& live = tabs.active();
    const auto& market = live.market;
    require(!live.error && market.first() == 0 && market.last() == frames - 1 &&
            market.timestamp_ms(frames - 1) - market.timestamp_ms(0) == (frames - 1) * bm::Market::interval_ms,
            "Live tab lost early history while in the background");
    bm::Market::PriceVolume profile[1]{};
    market.session_profile_until(0, 19000, profile);
    require(profile[0][0] == 0 && profile[0][1] == 10 && market.session_volume(19000, true) == frames * 10,
            "First live frame included later trades in its profile");

    live.layout.update(D2D1::SizeF(1440, 902), live.view);
    live.zoom(500, 300, 1.e-5, false);
    const auto left = [&] { return live.view.right + 1 - live.width() / live.view.step; };
    require(live.view.right == market.head() && std::abs(left()) < 1.e-6,
            "Zooming out did not fit all available live frames");
    live.zoom(500, 300, 4, false);
    live.pan(-4 * live.width());
    const auto right = live.view.right;
    tabs.tick(bm::Market::interval_ms);
    require(market.last() == frames && !live.follow && live.view.right == right &&
            right < frames / 2 && std::abs(left()) < 1.e-6,
            "New data displaced the oldest visible live frames");
    live.action(bm::Latest);
    require(live.follow && live.view.right == market.head(), "Latest did not return to the live edge");

    live.disconnect();
    tabs.connect(L"AAPL", 11111);
    tabs.tick(bm::Market::interval_ms);
    const auto& reconnected = tabs.active().market;
    require(tabs.count() == 2 && reconnected.first() == 0 && reconnected.last() == 0 &&
            reconnected.session_volume(19000, true) == 10,
            "Reconnecting mixed previous live history into the new session");
    finish(tabs);
}

void check_live_previews() {
    Scratch temp;
    Tabs tabs(false);
    tabs.setAutoRecord(temp.autoDir);
    tabs.connect(L"PREVIEW", 11111);
    auto& s = tabs.active();
    const auto& m = s.market;
    // This stream emits two partial versions and a close per interval.
    // Include the first frame of a new 256-frame live index block.
    constexpr int frames = 256;
    for (int i = 0; i <= frames * 3; ++i) {
        tabs.tick(25);
        const auto& c = m.at(m.last());
        require(s.automaticRecording() && m.last() == i / 3 && c.events.size() == (i % 3) + 1u &&
                c.events.back().sequence == i + 1u && s.view.right == m.head() &&
                (c.throughNs == bm::Column::durationNs) == (i % 3 == 2),
                "Live preview waited for close or created an extra interval");
    }
    const auto first = s.recordingPath();
    // The producer has supplied the second prefix since the last visible tick.
    // Stopping must seal that version without sealing the live preview itself.
    s.stopRecording();
    s.stopRecording();
    require(m.last() == frames && m.at(frames).throughNs == 2000001 &&
            m.session_volume(14000,true) == (frames + 1) * 10 &&
            m.session_volume(14000,false) == frames * 10 &&
            m.session_neutral_volume(14000) == (frames + 1) * 10,
            "Stopping ignored the newest pending prefix or double counted its trades");
    int n = 0;
    m.visitTrades(0, frames, [&](const bm::Market::Print& trade) {
        require(trade.frame == n / 3 && trade.index == n % 3, "Live trade index contains stale prefixes");
        ++n;
    });
    require(n == frames * 3 + 2, "Live trade index lost or duplicated a prefix");
    waitFor(tabs, [&] { return !s.saving; });
    require(!s.saveFailed && s.connected, "Stopping a live preview interrupted the subscription");
    bm::Replay replay;
    replay.open(first);
    require(replay.size() == frames + 1 && replay.hasEvents() && replay.warning().empty(),
            "Auto recording wrote intermediate previews as additional frames");
    bm::Column c;
    n = 0;
    while (replay.read_next(c)) {
        require(c.throughNs == bm::Column::durationNs && c.events.size() == (n < frames*3 ? 3u : 2u),
                "Preview recording left an unsealed or incomplete interval");
        for (const auto& event : c.events)
            require(event.sequence == static_cast<std::uint64_t>(++n), "Recorded preview sequence mismatch");
    }
    require(n == frames * 3 + 2, "Stop lost the final partial interval");

    // Enabling auto recording mid-interval must pin only closed history.
    // The producer seals the pending second prefix when disconnected.
    tabs.setAutoRecord({});
    s.disconnect();
    tabs.connect(L"PREVIEW", 11111);
    tabs.tick(25);
    tabs.setAutoRecord(temp.autoDir);
    const auto second = s.recordingPath();
    finish(tabs);
    require(second != first && tabs.takeError().empty(), "Preview reconnect failed");
    replay.open(second);
    require(replay.size() == 1 && replay.read_next(c) && c.events.size() == 2 &&
            c.events.back().sequence == 2, "Rapid disconnect duplicated or omitted a live preview");
}

void check_quiet_preview_stop() {
    Scratch temp;
    // The worker holds one open batch with no further pushes. Repeated UI
    // refreshes must not submit it, and each stop route should seal it once.
    for (const bool manual : {false, true}) {
        Tabs tabs(false);
        if (!manual) tabs.setAutoRecord(temp.autoDir);
        tabs.connect(L"QUIET", 11111);
        auto& s = tabs.active();
        tabs.tick(25);
        if (manual) s.record(temp.apple);
        const auto path = s.recordingPath();
        for (int i = 0; i < 3; ++i) tabs.tick(25);
        require(s.recording && s.market.last() == 0 && s.market.at(0).throughNs == 1000001 &&
                s.market.session_volume(14000,true) == 10, "A quiet live prefix was duplicated");
        if (manual) s.stopRecording();
        s.disconnect();
        s.stopRecording();
        require(s.market.last() == 0 && s.market.at(0).throughNs == bm::Column::durationNs &&
                s.market.session_volume(14000,true) == 10, "A quiet close did not replace its prefix");
        finish(tabs);
        require(tabs.takeError().empty(), "Unable to save a quiet prefix");
        bm::Replay replay;
        replay.open(path);
        bm::Column c;
        require(replay.size() == 1 && replay.read_next(c) && c.events.size() == 1 &&
                c.events[0].sequence == 1 && c.trades.size() == 1 && !replay.read_next(c),
                "A quiet prefix was saved more than once or lost");
    }
}

void check_auto_record_history() {
    Scratch temp;
    Tabs tabs(false);
    tabs.openReplay(temp.nvda, true);
    waitFor(tabs, [&] { return !tabs.active().loading; });
    require(!tabs.active().error, "Failed to prepare the replay tab");
    tabs.connect(L"AAPL", 11111);
    auto& live = tabs.active();
    // The cached prefix alone is larger than the writer's live queue.
    constexpr int cached = 2049, incoming = 17;
    for (int i = 0; i < cached; ++i) tabs.tick(100);
    require(!live.recording && live.market.last() == cached - 1, "Bad initial recording state");
    const auto first = live.market.timestamp_ms(0);
    live.playPause();
    tabs.switchTo(0);
    tabs.setAutoRecord(temp.autoDir);
    const auto file = live.recordingPath();
    require(live.autoRecordEnabled() && live.automaticRecording() && live.recording &&
            file.parent_path() == temp.autoDir && file.extension() == ".ddr",
            "Auto recording missed a paused background tab or used the wrong format");
    for (int i = 0; i < incoming; ++i) tabs.tick(100);
    require(live.paused && live.view.right == cached - 1 && !tabs.active().recording &&
            !tabs.active().autoRecordEnabled() && tabs.anyRecording() && !tabs.anyRecording(false),
            "Auto recording unpaused live data or recorded a replay");
    tabs.setAutoRecord({});
    require(!live.autoRecordEnabled() && !tabs.anyRecording(), "Turning off auto recording left a writer active");
    finish(tabs);
    require(tabs.takeError().empty(), "Auto recording failed during backfill or shutdown");

    bm::Replay replay;
    replay.open(file);
    // Stopping drains one more completed frame prepared by mock status().
    constexpr int count = cached + incoming + 1;
    require(replay.symbol() == "US.AAPL" && replay.size() == count && replay.timestamp_ms(0) == first,
            "Saved live history has the wrong start or frame count");
    bm::Column c;
    for (int i = 0; i < count; ++i)
        require(replay.read_next(c) && c.timestamp_ms == first + i * bm::Market::interval_ms &&
                c.bid == 19000 && c.trades.size() == 1 && c.trades.front().size == 10,
                "Missing, repeated or empty frame between cached and incoming data");
}

void check_auto_record_controls() {
    Scratch temp;
    fs::create_directory(temp.autoDir);
    Tabs tabs(false);
    tabs.connect(L"AAPL", 11111);
    tabs.tick(100);
    tabs.record(temp.apple);
    const auto& manual = tabs.active();
    tabs.setAutoRecord(temp.autoDir);
    tabs.connect(L"NVDA", 11111);
    auto& live = tabs.active();
    tabs.tick(100);
    require(live.automaticRecording() && live.recording && manual.recording && !manual.automaticRecording() &&
            tabs.anyRecording(false),
            "Auto recording missed a new subscription or took over a manual recording");
    const auto original = live.recordingPath();
    live.stopRecording();
    waitFor(tabs, [&] { return !live.saving; });
    tabs.switchTo(0);
    tabs.tick(100);
    tabs.switchTo(1);
    tabs.tick(100);
    require(!live.recording && manual.recording, "Switching tabs restarted a manually stopped writer");

    tabs.setAutoRecord({});
    require(manual.recording && manual.recordingPath() == temp.apple,
            "Turning off auto recording stopped a manual recording");
    tabs.setAutoRecord(temp.autoDir);
    const auto restarted = live.recordingPath();
    require(live.automaticRecording() && restarted != original, "Re-enabling reused or skipped a recording");
    live.stopRecording();
    waitFor(tabs, [&] { return !live.saving; });
    live.disconnect();
    tabs.connect(L"NVDA", 11111);
    tabs.tick(100);
    const auto reconnected = live.recordingPath();
    require(live.automaticRecording() && reconnected != restarted && reconnected != original,
            "Reconnect did not start a separate automatic recording");
    finish(tabs);
    require(tabs.takeError().empty(), "Auto recording failed across a toggle or reconnect");
    bm::Replay replay;
    replay.open(original);
    require(replay.symbol() == "US.NVDA" && replay.size() == 2, "The first automatic file was overwritten");
    replay.open(reconnected);
    require(replay.symbol() == "US.NVDA" && replay.size() == 3, "Shutdown lost the final live interval");
}

void check_auto_record_fast_reconnect() {
    Scratch temp;
    Tabs tabs(false);
    tabs.setAutoRecord(temp.autoDir);
    tabs.connect(L"AAPL", 11111);
    tabs.tick(100);
    const auto first = tabs.active().recordingPath();
    tabs.active().disconnect();
    require(tabs.active().saving, "Disconnect failed to start saving");
    // No UI ticks between reconnect and exit. The second feed's first and
    // final frames must both survive the first file's pending close.
    tabs.connect(L"AAPL", 11111);
    finish(tabs);
    require(tabs.takeError().empty(), "Fast reconnect reported a save error");
    int count = 0;
    for (const auto& item : fs::directory_iterator(temp.autoDir)) {
        if (item.path().extension() != ".ddr") continue;
        bm::Replay replay;
        replay.open(item.path());
        require(replay.symbol() == "US.AAPL" && replay.size() == (item.path() == first ? 3 : 2),
                "Fast reconnect mixed or lost frames");
        ++count;
    }
    require(count == 2 && fs::exists(first), "Expected separate files across a fast reconnect");
}

void check_auto_record_failure() {
    Scratch temp;
    Tabs tabs(false);
    tabs.setAutoRecord(temp.nvda); // An existing file cannot be a recording directory.
    tabs.connect(L"AAPL", 11111);
    tabs.openReplay(temp.nvda);
    std::wstring error;
    waitFor(tabs, [&] { error = tabs.takeError(); return !error.empty(); });
    require(error.find(L"AAPL") != std::wstring::npos, "Auto recording failed without naming its tab");
    for (int i = 0; i < 10; ++i) tabs.tick(100);
    require(!tabs.anyRecording() && tabs.at(0).saveFailed && tabs.at(0).connected && tabs.at(0).market.last() >= 10,
            "A recording error interrupted the feed or restarted the failed writer");
    finish(tabs);
    require(tabs.takeError().empty(), "Auto recording repeated a background error");
}

void check_background_failure() {
    Scratch temp;
    Tabs tabs(temp.config);
    tabs.connect(L"AAPL", 11111);
    tabs.tick(100);
    tabs.record(temp.dir / "missing" / "record.ddr");
    tabs.connect(L"NVDA", 11111);
    waitFor(tabs, [&] { return tabs.at(0).saveFailed; });
    require(tabs.takeError().find(L"AAPL") != std::wstring::npos,
            "Background recording failure was not immediately attributed to its tab");
    tabs.tick(100);
    require(tabs.at(0).saveFailed && tabs.takeError().empty(), "Failure was repeated on the next tick");
    tabs.close(0);
    waitFor(tabs, [&] { return !tabs.anySaving(); });
    require(tabs.takeError().empty(), "Closing the failed background tab repeated its error");

    // Each recording attempt gets its own notification, even on the same tab.
    for (int attempt = 0; attempt < 2; ++attempt) {
        tabs.record(temp.dir / "missing" / "again.ddr");
        waitFor(tabs, [&] { return tabs.active().saveFailed; });
        require(tabs.takeError().find(L"NVDA") != std::wstring::npos,
                "A new recording failure was suppressed");
    }
    finish(tabs);
    require(tabs.takeError().empty(), "Shutdown repeated an acknowledged recording error");
}

void check_fifty_tabs() {
    // Run entirely against the in-process feed. This tests the UI session
    // lifecycle separately from the opt-in OpenD subscription limit probe.
    Scratch temp;
    fs::create_directory(temp.config.parent_path());
    constexpr int count = 50;
    {
        std::ofstream profile(temp.config);
        profile << "DepthDesk/1\nport=11111\nactive=SYM49\n";
        for (int i = 0; i < count; ++i) profile << "SYM" << i << " 11111\n";
    }
    const int started = starts, stopped = stops;
    Tabs tabs(temp.config);
    tabs.restore();
    require(tabs.count() == count && tabs.activeIndex() == count-1 && tabs.active().connected,
            "Restoring 50 tabs did not prioritize the last active symbol");
    for (int i = 0; i < count + 2; ++i) tabs.tick(50);
    for (int i = 0; i < count; ++i) {
        const auto& tab = tabs.at(i);
        require(tab.connected && tab.hasData() && !tab.error &&
                tab.symbol == L"SYM" + std::to_wstring(i), "A background subscription was lost");
    }
    const auto last = tabs.active().market.last();
    tabs.switchTo(0);
    tabs.tick(100);
    require(tabs.at(count-1).market.last() > last, "Inactive symbol stopped receiving data");
    tabs.connect(L"US.SYM49", 11111);
    require(tabs.activeIndex() == count-1 && starts == started + count, "Duplicate feed on tab switch");
    finish(tabs);
    require(tabs.takeError().empty() && stops == stopped + count, "Some of the 50 workers failed to stop");
}

void check_parallel_recordings() {
    Scratch temp;
    Tabs tabs(false);
    tabs.setAutoRecord(temp.autoDir);
    constexpr int count = 50, frames = 300;
    std::vector<fs::path> files;
    for (int i = 0; i < count; ++i) tabs.connect(L"BATCH" + std::to_wstring(i), 11111);
    // Each simulated interval has one book update, three trades and two
    // replaceable previews. Shutdown also seals the next partial interval.
    for (int t = 0; t < frames * 3; ++t) {
        if (t % 43 == 0) tabs.switchTo(t % count);
        tabs.tick(25);
    }
    for (int i = 0; i < count; ++i) {
        require(tabs.at(i).automaticRecording(), "Parallel recorder did not start");
        files.push_back(tabs.at(i).recordingPath());
    }
    finish(tabs);
    require(tabs.takeError().empty(), "Parallel recording reported a failure");
    for (int i = 0; i < count; ++i) {
        bm::Replay replay;
        replay.open(files[i]);
        require(replay.size() == frames + 1 && replay.symbol() == "US.BATCH" + std::to_string(i) &&
                replay.hasEvents() && replay.warning().empty(), "Mixed, lost or truncated recordings");
        bm::Column c;
        int sequence = 0;
        while (replay.read_next(c)) {
            const int frame = static_cast<int>(replay.position());
            require(c.depth(14000) == 101 + frame && c.changes.size() == 1 &&
                    c.changes.front().before == 100 + frame && c.events.size() == c.trades.size() + 1 &&
                    c.trades.size() == (frame == frames ? 1u : 3u), "Incorrect parallel depth or trade count");
            for (const auto& e : c.events)
                if (e.tradeIndex >= 0)
                    require(e.sequence == static_cast<std::uint64_t>(++sequence), "Duplicate or missing trade");
        }
        require(sequence == frames * 3 + 1, "Final partial interval lost");
    }
}

void check_port_change() {
    Scratch temp;
    {
        Tabs tabs(temp.config);
        tabs.connect(L"AAPL", 11111);
        tabs.tick(100);
        tabs.record(temp.apple);
        rejects([&] { tabs.connect(L"AAPL", 22222); });
        require(tabs.active().recording && tabs.active().port == 11111, "Recording changed port");
        tabs.active().stopRecording();
        tabs.connect(L"AAPL", 22222);
        require(tabs.count() == 1 && tabs.active().saving && !tabs.active().canRecord() &&
                tabs.active().port == 22222, "Port change interrupted a pending writer");
        waitFor(tabs, [&] { return !tabs.anySaving(); });
        bm::Replay replay;
        replay.open(temp.apple);
        require(replay.symbol() == "US.AAPL" && replay.size() == 2,
                "Port change did not preserve the prior queued recording");
        tabs.active().disconnect();
        finish(tabs);
    }
    Tabs restored(temp.config);
    restored.restore();
    require(restored.active().symbol == L"AAPL" && restored.active().port == 22222 &&
            restored.active().connected, "Disconnect removed a saved symbol");
    finish(restored);
}
} // namespace

int main() {
    try {
        require(bm::Session::selfTest(), "Isolated session recording and replay test failed");
        check_first_run();
        check_restore();
        check_independent_recordings();
        check_errors();
        check_background_updates();
        check_live_history();
        check_live_previews();
        check_quiet_preview_stop();
        check_auto_record_history();
        check_auto_record_controls();
        check_auto_record_fast_reconnect();
        check_auto_record_failure();
        check_background_failure();
        check_port_change();
        check_fifty_tabs();
        check_parallel_recordings();
        require(starts == stops, "A worker survived tab shutdown");
        std::cout << "Empty startup, restore, tab isolation and final recording flush passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
