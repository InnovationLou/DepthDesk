#include "session.hpp"
#include "replay.hpp"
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

struct Fixture {
    fs::path dir = fs::temp_directory_path() /
        ("DepthDesk-events-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
    fs::path csv = dir / "ticker.csv";
    Fixture() { check(fs::create_directory(dir), "Cannot create scratch directory"); }
    ~Fixture() {
        std::error_code ec;
        fs::remove(csv, ec);
        fs::remove(dir / "ticker.events", ec);
        fs::remove(dir, ec);
    }
};

// Construct real Recorder input. L is an entire atomic snapshot update and T
// is a ticker push, which by itself never removes liquidity from the book.
void makeRecording(const fs::path& path) {
    bm::Recorder out;
    out.start(path, "US.TEST.PR");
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
    fs::remove(fs::path(file).replace_extension(".events"));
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
}

// Optional: pass the SOXL opening CSV with its .events and .prints.csv siblings.
void nasdaq(const fs::path& path) {
    Session s;
    open(s,path);
    check(s.symbol == L"SOXL" && s.total > 658, "Expected SOXL opening replay");
    s.seekTo(657,false);
    waitFor(s,[&]{ return !s.loading; });
    check(s.paused && s.market.last() == 657 && current(s).eventSource == EventSource::Nasdaq,
          "Did not seek to the frame before 09:31:05.800");
    const auto priorBuy = s.market.session_volume(21968,true);
    const auto priorNeutral = s.market.session_neutral_volume(21987);
    bool added = false, filled = false;
    for (std::size_t n = 1; n <= 54; ++n) {
        step(s,658,n);
        const auto& c = current(s);
        const auto& e = c.events.back();
        check(c.prints.size() == c.trades.size(), "Per-print ledger misaligned after seek");
        const int neutral = (e.sequence >= 61578247) + (e.sequence >= 61578251);
        check(s.market.session_neutral_volume(21987) == priorNeutral + 100 * neutral,
              "Early or missing non-displayed print");
        if (e.sequence == 61580063) {
            check(e.kind == 'A' && e.offsetNs == 6497784 && c.ask == 21968 &&
                  c.depth(21968) == 9 && c.trades.size() == 2, "Expected 9-share offer");
            added = true;
        } else if (e.sequence == 61580068) {
            check(added && e.kind == 'E' && e.offsetNs == 6518757 && e.tradeIndex == 2 &&
                  c.askAt(n-1) == 21968 && c.depthAt(21968,n-1) == 9 &&
                  c.ask == 22015 && c.depth(21968) == 0 && c.trades.size() == 3 &&
                  c.trades[2].price == 21968 && c.trades[2].size == 9 && c.trades[2].buy &&
                  c.prints[2].sequence == e.sequence && c.prints[2].match == 1699338,
                  "SOXL 09:31:05.806518757 execution does not match order book");
            filled = true;
        }
        check(s.market.session_volume(21968,true) == priorBuy + (filled ? 9 : 0),
              "Future or duplicate SOXL execution in cumulative volume");
    }
    check(filled && current(s).ask == 22023 && current(s).changes.size() == 55, "SOXL frame end mismatch");
    s.seekTo(658,false);
    waitFor(s,[&]{ return !s.loading; });
    check(current(s).events.size() == 54 && current(s).ask == 22023 &&
          s.market.session_volume(21968,true) == priorBuy + 9 &&
          s.market.session_neutral_volume(21987) == priorNeutral + 200, "Seek and stepping disagree");
    std::cout << "SOXL frame 658: 54 events, 55 changes, 3 trades verified.\n";
}
} // namespace

int main(int argc, char** argv) {
    try {
        Fixture fixture;
        makeRecording(fixture.csv);
        checkAutoBackfill(fixture.csv);
        singleSteps(fixture.csv);
        clockPlayback(fixture.csv);
        stepFromView(fixture.csv);
        if (argc > 1) nasdaq(argv[1]);
        std::cout << "Intraframe replay passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
