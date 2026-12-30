#include "session.hpp"
#include "replay.hpp"
#include "depth_history.hpp"
#include "mock_futu.hpp"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
using bm::Column;
using bm::EventSource;
using bm::Session;

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

// Let the asynchronous reader fill its queue without adding simulated time.
template<class Predicate>
void waitFor(Session& s, Predicate ready) {
    const auto end = std::chrono::steady_clock::now() + 40s;
    do {
        s.tick(0);
        check(!s.error, "Replay failed");
        if (ready()) return;
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < end);
    throw std::runtime_error("Timed out waiting for replay reader");
}

const Column& current(const Session& s) {
    return s.market.at(s.market.last());
}

void open(Session& s, const fs::path& path) {
    s.layout.update({1440, 938}, s.view);
    s.openReplay(path);
    waitFor(s, [&]{ return !s.loading; });
    check(s.market.last() == 0 && !s.paused && current(s).detailed(), "No event playback");
    check(current(s).events.empty() && current(s).trades.empty(), "First frame leaked future events");
}

void step(Session& s, int frame, std::size_t count) {
    s.singleStep();
    waitFor(s, [&]{ return s.market.last() >= frame && current(s).events.size() >= count; });
    check(s.paused && s.market.last() == frame && current(s).events.size() == count,
          "Single step skipped an event");
    bm::Market::validate(current(s));
}

void back(Session& s, int frame, std::size_t count) {
    s.previousEvent();
    waitFor(s, [&]{ return !s.loading; });
    const auto& c = current(s);
    check(s.paused && s.follow && s.market.last() == frame && c.events.size() == count &&
          c.throughNs == (count ? c.events.back().offsetNs + 1 : 1),
          "Reverse step skipped an event or selected a wrong clock position");
    bm::Market::validate(c);
}

struct Fixture {
    fs::path dir = fs::temp_directory_path() /
        ("DepthDesk-events-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
    fs::path recording = dir / "ticker.ddr";
    Fixture() { check(fs::create_directory(dir), "Cannot create scratch directory"); }
    ~Fixture() {
        std::error_code ec;
        fs::remove(recording, ec);
        fs::remove(dir / "gap.ddr", ec);
        fs::remove(dir / "burst.ddr", ec);
        fs::remove(dir, ec);
    }
};

// Construct real Recorder input. L is an entire atomic snapshot update and T
// is a ticker push, which by itself never removes liquidity from the book.
void makeRecording(const fs::path& path) {
    bm::Recorder out;
    out.startNew(path, "US.TEST.PR");
    Column c;
    c.timestamp_ms = 1767605400000LL;
    c.eventSource = EventSource::Futu;
    c.openBid = c.bid = 10000;
    c.openAsk = c.ask = 10200;
    c.bids[0] = 40;
    c.bids[1] = 16;
    c.asks[0] = 30;
    c.asks[10] = 8;
    c.extra_bids = {{9690, 90.f}};
    c.extra_asks = {{10328, 13.f}, {10600, 100.f}};
    c.changes = {
        {10000,20,0,true}, {9999,11,16,true}, {9872,6,9,true},
        {10200,27,0,false}, {10050,0,7,false}, {10440,100,13,false},
        {10000,0,40,true}, {9872,9,0,true}, {10050,7,0,false},
        {10200,0,30,false}, {10440,13,0,false}
    };
    c.trades = {{10050,7,true}, {10001,5,false,true}};
    c.events = {
        {10000000,1,9999,10050,-1,6,'L',0},
        {10000000,2,9999,10050,0,6,'T',1767623400001LL},
        {10000000,3,9999,10050,1,6,'T',1767623400001LL},
        {65000000,4,10000,10200,-1,11,'L',0}
    };
    out.write(c);
    c.timestamp_ms += 100;
    c.events.clear();
    c.changes.clear();
    c.trades.clear();
    out.write(c); // Silent checkpoint between active frames.
    c.timestamp_ms += 100;
    c.bids[0] = 25;
    c.changes = {{10000,40,25,true}};
    c.trades = {{10000,15,false}, {10200,5,true}};
    c.events = {
        {3000000,5,10000,10200,0,0,'T',1767623400200LL},
        {33000000,6,10000,10200,-1,1,'L',0},
        {90000000,7,10000,10200,1,1,'T',1767623400280LL}
    };
    out.write(c);
    out.stop();
}

void checkAutoBackfill(const fs::path& path) {
    bm::Replay original;
    original.open(path);
    Session s;
    s.symbol = L"TEST.PR";
    Column frame;
    while (original.read_next(frame)) s.market.append(std::move(frame));
    s.latest(true);
    s.paused = true;
    // Disconnected tabs still have useful history. Pin it before eviction.
    s.setAutoRecord(path.parent_path());
    const auto file = s.recordingPath();
    check(file.extension() == ".ddr", "Auto recording did not choose the binary event format");
    s.market.trimHistory(0);
    waitFor(s, [&] { return !s.saving; });
    check(!s.saveFailed && !s.recording && !s.connected, "Could not save the cached book after disconnect");
    bm::Replay saved;
    saved.open(file);
    check(saved.hasEvents() && saved.warning().empty() && saved.size() == 3 &&
          saved.read_next(frame) && frame.events.size() == 4 && frame.events[1].sourceMs == 1767623400001LL &&
          frame.changes.size() == 11 && frame.trades.size() == 2 && frame.depthAt(10000, 0) == 20 &&
          saved.read_next(frame) && frame.events.empty() && saved.read_next(frame) && frame.bids[0] == 25,
          "Automatic cache export lost event order or depth");
    saved = bm::Replay{};
    fs::remove(file);
}

void checkOpening(const Session& s) {
    const auto& c = current(s);
    check(s.total == 3 && s.symbol == L"TEST.PR" && c.eventSource == EventSource::Futu, "Missing Futu events");
    check(c.bid == 10000 && c.ask == 10200 && c.depth(10000) == 20 && c.depth(9999) == 11 &&
          c.depth(9872) == 6 && c.depth(10200) == 27 && c.depth(10440) == 100 &&
          c.depth(9690) == 90 && c.depth(10600) == 100 && c.depth(10050) == 0,
          "Opening dense or sparse depth not reconstructed");
    check(c.trades.empty() && c.changes.empty() && s.market.volume(10050,true) == 0 &&
          s.market.session_volume(10050,true) == 0 && s.market.session_neutral_volume(10001) == 0,
          "Future executions in opening profile");
}

void checkDepthHistory(const bm::Market& market) {
    // The full recording is available, but a hover must only see events up to its timestamp.
    const auto before = bm::depthHistory(market, 0, 9999999, 10000);
    check(before.current == 20 && before.changes.empty(), "Depth changed before the 10 ms update");
    const auto at = bm::depthHistory(market, 0, 10000000, 10000);
    check(at.current == 0 && at.changes.size() == 1 &&
          at.changes[0].before == 20 && at.changes[0].after == 0 &&
          at.changes[0].frame == 0 && at.changes[0].offsetNs == 10000000,
          "Missing 10 ms depth update or double-counted simultaneous tickers");
    const auto offer = bm::depthHistory(market, 0, 10000000, 10050);
    check(offer.current == 7 && offer.changes.size() == 1 && offer.changes[0].before == 0 &&
          offer.changes[0].after == 7, "A ticker incorrectly reduced the displayed offer");
    const auto distant = bm::depthHistory(market, 0, 64999999, 10440);
    check(distant.current == 13 && distant.changes.size() == 1 && distant.changes[0].before == 100,
          "History lost a sparse ask or included its later disappearance");
    const auto silent = bm::depthHistory(market, 1, 50000000, 10000);
    check(silent.current == 40 && silent.changes.size() == 2 &&
          silent.changes[0].frame == 0 && silent.changes[0].offsetNs == 65000000 &&
          silent.changes[0].before == 0 && silent.changes[0].after == 40 &&
          silent.changes[1].offsetNs == 10000000, "Silent frame broke depth history");
    const auto prior = bm::depthHistory(market, 2, 32999999, 10000);
    check(prior.current == 40 && prior.changes.size() == 2, "Depth changed before 233 ms");
    const auto updated = bm::depthHistory(market, 2, 33000000, 10000);
    check(updated.current == 25 && updated.changes.size() == 3 &&
          updated.changes[0].frame == 2 && updated.changes[0].offsetNs == 33000000 &&
          updated.changes[0].before == 40 && updated.changes[0].after == 25 &&
          updated.changes[1].frame == 0 && updated.changes[1].offsetNs == 65000000 &&
          updated.changes[2].frame == 0 && updated.changes[2].offsetNs == 10000000,
          "Depth history did not include the 233 ms update in newest-first order");
}

void singleSteps(const fs::path& path) {
    Session s;
    open(s,path);
    checkOpening(s);
    step(s,0,1);
    const auto& book = current(s);
    check(book.bid == 9999 && book.ask == 10050 && book.trades.empty() &&
          book.depth(10000) == 0 && book.depth(9999) == 16 && book.bids[127] == 9 &&
          book.depth(10050) == 7 && book.depth(10200) == 0 && book.depth(10210) == 8 &&
          book.depth(10440) == 13 && book.depth(10600) == 100 && book.changes.size() == 6,
          "Partial snapshot or invalid dense/sparse transition");
    check(s.market.session_volume(10050,true) == 0, "Same-time trade published before ticker push");
    const auto partial = bm::depthHistory(s.market, 0, book.throughNs - 1, 10000);
    check(partial.current == 0 && partial.changes.size() == 1 && partial.changes[0].before == 20 &&
          partial.changes[0].after == 0, "Partial replay exposed a later depth update");
    step(s,0,2);
    check(current(s).events.back().sequence == 2 && current(s).events.back().sourceMs == 1767623400001LL &&
          current(s).trades.size() == 1 && current(s).depth(10050) == 7 &&
          s.market.session_volume(10050,true) == 7 && s.market.session_neutral_volume(10001) == 0,
          "Ticker ordering, timestamp or independent order book incorrect");
    step(s,0,3);
    check(current(s).events.back().sequence == 3 && s.market.session_neutral_volume(10001) == 5,
          "Second simultaneous trade missing");
    step(s,0,4);
    check(current(s).depth(10000) == 40 && current(s).depth(10050) == 0 &&
          current(s).depth(10440) == 0 && current(s).depth(9872) == 0, "Closing update missing");
    step(s,2,1);
    check(current(s).events.back().sequence == 5 && current(s).depth(10000) == 40 &&
          s.market.session_volume(10000,false) == 15 && s.market.session_volume(10200,true) == 0 &&
          s.market.at(1).events.empty() && s.market.at(1).depth(10000) == 40 && !s.finished(),
          "Step across silent frame leaked subsequent updates");
    step(s,2,2);
    check(current(s).depth(10000) == 25 && current(s).trades.size() == 1, "Late update not applied");
    step(s,2,3);
    check(s.market.session_volume(10200,true) == 5 && s.market.session_volume(10050,true) == 7 &&
          s.market.volume(10050,true) == 7 && s.market.session_neutral_volume(10001) == 5,
          "Repeated partial updates double-counted a print");
    checkDepthHistory(s.market);
    back(s,2,2);
    check(s.market.session_volume(10200,true) == 0 && current(s).depth(10000) == 25,
          "Rewinding left a future execution in the volume profile");
    back(s,2,1);
    check(current(s).depth(10000) == 40 && s.market.session_volume(10000,false) == 15,
          "Rewinding failed to restore the opening depth");
    back(s,0,4);
    check(s.market.session_volume(10000,false) == 0 && s.market.session_neutral_volume(10001) == 5,
          "Rewinding across a silent interval corrupted session totals");
    step(s,2,1);
    back(s,0,4);
    back(s,0,3);
    back(s,0,2);
    check(current(s).events.back().sequence == 2 && s.market.session_neutral_volume(10001) == 0 &&
          s.market.session_volume(10050,true) == 7, "Rewind merged simultaneous executions");
    back(s,0,1);
    check(current(s).ask == 10050 && s.market.session_volume(10050,true) == 0,
          "Reverse step removed a simultaneous book update");
    back(s,0,0);
    checkOpening(s);
    back(s,0,0);
    step(s,0,1);
    step(s,0,2);
    check(s.market.session_volume(10050,true) == 7, "Direction switch duplicated the first execution");
}

void clockPlayback(const fs::path& path) {
    Session s;
    open(s,path);
    s.rate = 2;
    s.tick(4);
    checkOpening(s);
    s.tick(2.5); // 13 ms elapsed. All three events at 10 ms are now due.
    check(current(s).events.size() == 3 && current(s).trades.size() == 2 &&
          current(s).ask == 10050, "Clock skipped simultaneous events or advanced too far");
    s.playPause();
    const auto head = s.market.head();
    s.tick(500);
    check(s.market.head() == head && s.paused, "Paused clock advanced");
    s.playPause();
    s.rate = 1;
    s.tick(60);
    check(current(s).events.size() == 4 && current(s).ask == 10200, "Resume lost remaining frame");
    s.rate = 4;
    s.tick(33); // 205 ms elapsed, one event due in final frame.
    waitFor(s,[&]{ return s.market.last() == 2; });
    check(current(s).events.size() == 1 && current(s).depth(10000) == 40 &&
          !s.finished() && !s.paused, "Clock leaked final frame or stopped early");
    s.tick(30);
    check(s.finished() && s.paused && current(s).depth(10000) == 25 &&
          s.market.session_volume(10000,false) == 15 && s.market.session_volume(10200,true) == 5,
          "Last interval did not finish correctly");
    s.playPause();
    waitFor(s,[&]{ return !s.loading; });
    checkOpening(s);
}

void stepFromView(const fs::path& path) {
    Session s;
    open(s,path);
    s.seekTo(2);
    waitFor(s,[&]{ return !s.loading; });
    s.focusEvent(.30); // 50 ms window ends at 55 ms, before L #4.
    check(!s.follow && s.finished(), "Expected detached zoom");
    s.singleStep();
    waitFor(s,[&]{ return !s.loading && s.market.last()==0 && current(s).events.size()==4; });
    check(s.follow && s.paused && current(s).throughNs == 65000001 &&
          s.market.session_volume(10000,false)==0, "Stepping from historical view went to end of file");
    s.focusEvent(.30);
    s.playPause();
    waitFor(s,[&]{ return !s.loading; });
    check(s.follow && !s.paused && current(s).throughNs == 55000000 &&
          current(s).events.size()==3 && current(s).ask==10050, "Did not resume at visible edge");
    s.seekTo(2);
    waitFor(s,[&]{ return !s.loading; });
    s.focusEvent(.30);
    back(s,0,2);
    check(current(s).events.back().sequence == 2 && s.market.session_neutral_volume(10001)==0,
          "Reverse stepping ignored the visible edge or combined equal timestamps");
}

void reverseAcrossWindow(const fs::path& path) {
    // The previous event lies beyond the replay chart's in-memory history.
    // Loading an earlier window must retire the old forward prefetch queue.
    constexpr int last = bm::Market::capacity + 4;
    bm::Recorder out;
    out.startNew(path, "US.GAP");
    Column c;
    c.eventSource = EventSource::Futu;
    c.openBid = c.bid = 10000;
    c.openAsk = c.ask = 10001;
    c.bids[0] = c.asks[0] = 20;
    for (int i = 0; i <= last; ++i) {
        c.timestamp_ms = 1767605400000LL + 100LL * i;
        if (i == 1 || i == last) {
            c.events = {{0, static_cast<std::uint64_t>(i), c.bid, c.ask, 0, 0, 'T'}};
            c.trades = {{10001, 10, true}};
        }
        out.write(c);
        c.events.clear();
        c.trades.clear();
    }
    out.stop();
    Session s;
    s.openReplay(path, true);
    waitFor(s,[&] { return !s.loading; });
    check(s.market.first() > 1 && s.market.session_volume(10001,true) == 20, "Expected an evicted event");
    back(s,1,1);
    check(s.market.session_volume(10001,true) == 10, "Prior window retained a future execution");
    back(s,0,0);
    check(s.market.session_volume(10001,true) == 0, "Could not rewind to a silent opening");
    step(s,1,1);
    check(current(s).events.front().sequence == 1 && s.market.session_volume(10001,true) == 10,
          "Forward prefetch skipped an execution at the interval boundary");
}

// A dense synthetic push burst after several compression blocks. The book
// removal follows a ticker at the same instant, in a separate atomic update.
void denseBurst(const fs::path& path) {
    bm::Recorder out;
    out.startNew(path, "US.BURST");
    Column frame;
    frame.eventSource = EventSource::Futu;
    frame.openBid = frame.bid = 21967;
    frame.openAsk = frame.ask = 22015;
    frame.bids[0] = frame.asks[0] = 20;
    frame.timestamp_ms = 1767605400000LL;
    for (int i = 0; i < 658; ++i) {
        out.write(frame);
        frame.timestamp_ms += bm::Market::interval_ms;
    }
    frame.trades = {{21987,100,false,true}, {21987,100,false,true}, {21968,9,true}};
    frame.events = {{1000000,1,21967,22015,0,0,'T'},
                    {2000000,2,21967,22015,1,0,'T'},
                    {6497784,0,21967,21968,-1,1,'L'},
                    {6518757,3,21967,21968,2,1,'T'},
                    {6518757,0,21967,22015,-1,2,'L'}};
    frame.changes = {{21968,0,9,false},{21968,9,0,false}};
    for (int n = 0; n < 48; ++n) {
        frame.changes.push_back({22015,20+n,21+n,false});
        frame.events.push_back({6600000+n*1000,0,21967,22015,-1,3+n,'L'});
    }
    frame.changes.push_back({22015,68,0,false});
    frame.ask = 22023;
    for (int n = 0; n < 4; ++n) {
        frame.changes.push_back({22023+n,0,20+n,false});
        frame.asks[n] = static_cast<float>(20+n);
    }
    frame.events.push_back({7000000,0,21967,22023,-1,55,'L'});
    out.write(frame);
    out.stop();

    Session s;
    open(s,path);
    check(s.symbol == L"BURST" && s.total == 659, "Expected synthetic DDR burst");
    s.seekTo(657,false);
    waitFor(s,[&]{ return !s.loading; });
    check(s.paused && s.market.last() == 657 && current(s).eventSource == EventSource::Futu,
          "Did not seek to the frame before 09:31:05.800");
    const auto priorBuy = s.market.session_volume(21968,true);
    const auto priorNeutral = s.market.session_neutral_volume(21987);
    bool added = false, filled = false;
    for (std::size_t n = 1; n <= 54; ++n) {
        step(s,658,n);
        const auto& c = current(s);
        const auto& e = c.events.back();
        const int neutral = n == 1 ? 1 : 2;
        check(s.market.session_neutral_volume(21987) == priorNeutral + 100 * neutral,
              "Early or missing neutral print");
        if (n == 3) {
            check(e.kind == 'L' && e.offsetNs == 6497784 && c.ask == 21968 &&
                  c.depth(21968) == 9 && c.trades.size() == 2, "Expected 9-share offer");
            added = true;
        } else if (n == 4) {
            check(added && e.kind == 'T' && e.offsetNs == 6518757 && e.tradeIndex == 2 &&
                  c.askAt(n-1) == 21968 && c.depthAt(21968,n-1) == 9 &&
                  c.ask == 21968 && c.depth(21968) == 9 && c.trades.size() == 3 &&
                  c.trades[2].price == 21968 && c.trades[2].size == 9 && c.trades[2].buy,
                  "Ticker moved the book before the subsequent update");
            filled = true;
        } else if (n == 5) {
            check(e.kind == 'L' && e.offsetNs == 6518757 && c.ask == 22015 && c.depth(21968) == 0,
                  "Missing same-time offer removal");
        }
        check(s.market.session_volume(21968,true) == priorBuy + (filled ? 9 : 0),
              "Future or duplicate execution in cumulative volume");
    }
    check(filled && current(s).ask == 22023 && current(s).changes.size() == 55, "Burst frame end mismatch");
    s.seekTo(658,false);
    waitFor(s,[&]{ return !s.loading; });
    check(current(s).events.size() == 54 && current(s).ask == 22023 &&
          s.market.session_volume(21968,true) == priorBuy + 9 &&
          s.market.session_neutral_volume(21987) == priorNeutral + 200, "Seek and stepping disagree");
    std::cout << "DDR frame 658: 54 events, 55 changes, 3 trades verified.\n";
}
} // namespace

int main() {
    try {
        Fixture fixture;
        makeRecording(fixture.recording);
        checkAutoBackfill(fixture.recording);
        singleSteps(fixture.recording);
        clockPlayback(fixture.recording);
        stepFromView(fixture.recording);
        reverseAcrossWindow(fixture.dir / "gap.ddr");
        denseBurst(fixture.dir / "burst.ddr");
        std::cout << "Intraframe replay passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
