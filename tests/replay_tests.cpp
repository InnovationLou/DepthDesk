#include "replay.hpp"
#include "test_market.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string_view>

namespace {
namespace fs = std::filesystem;
using bm::Market;
using bm::Column;
using bm::Replay;
using bm::Recorder;
using bm::EventSource;
constexpr auto opening = bm::test::TestMarket::open_ms;
const fs::path demo = "tests/fixtures/NVDA-demo.ddr";

void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

struct Scratch {
    fs::path root = fs::temp_directory_path() / ("DepthDesk-tests-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path file = root / u8"录制与回放.ddr";
    Scratch() { require(fs::create_directory(root), "Cannot create test directory"); }
    ~Scratch() {
        std::error_code ec;
        fs::remove(file, ec);
        fs::remove(root, ec);
    }
};

template<class Action>
void expect_error(Action operation, std::string_view reason = {}) {
    try {
        operation();
    } catch (const std::exception& e) {
        if (std::string_view(e.what()).find(reason) != std::string_view::npos) return;
        throw;
    }
    throw std::runtime_error("Expected a failure");
}

void check_demo() {
    Replay reader;
    reader.open(demo);
    require(reader.symbol() == "US.NVDA" && reader.size() == 750 && reader.position() == -1 &&
            reader.hasEvents() && reader.warning().empty(), "Demo file identity");
    require(reader.timestamp_ms(749) - reader.timestamp_ms(0) == 74900, "Demo wall clock");
    Market market;
    reader.seek(market, 749);
    bool hasBook = false, hasTrade = false;
    for (auto i = market.first(); i <= market.last(); ++i) {
        const auto& c = market.at(i);
        require(c.eventSource == EventSource::Futu, "Demo lost event timeline");
        hasBook = hasBook || (c.has_bid() && c.has_ask());
        hasTrade = hasTrade || !c.trades.empty();
    }
    require(hasBook && hasTrade, "Missing demo book or executions");
}

void check_snapshots() {
    Scratch temp;
    Column row;
    row.timestamp_ms = opening;
    row.bid = 14000;
    row.ask = 14003;
    row.bids[0] = 500;
    row.asks[0] = 50;
    row.bids[127] = 137;
    row.extra_bids = {{12000, 41.f}, {13872, 42.f}};
    row.extra_asks = {{14131, 60.f}, {14888, 200.f}};
    row.trades = {{14000, 10, false}, {14003, 15, true}, {14001, 22, false, true}};
    Recorder sink;
    sink.startNew(temp.file, "US.NVDA");
    sink.write(row);
    const auto first = row;
    expect_error([&] { sink.write(row); });
    row.timestamp_ms += 100;
    row.trades = {{14001, 8, false, true}};
    row.ask = 0;
    row.asks.fill(0);
    row.extra_asks.clear();
    sink.write(row);
    sink.stop();
    sink.stop();
    require(!sink.active(), "Stop must close the file");
    expect_error([&] { sink.write(row); });

    Replay reader;
    reader.open(temp.file);
    require(reader.size() == 2 && reader.warning().empty() && !reader.hasEvents(), "Snapshot recording");
    Column out;
    require(reader.read_next(out) && out.timestamp_ms == opening && out.depth(13873) == 137 &&
            out.depth(13872) == 42 && out.depth(12000) == 41 && out.depth(14131) == 60 &&
            out.depth(14888) == 200 && out.depth(13999) == 0, "Sparse ladder changed");
    require(out.trades == first.trades, "Trade order or direction changed");
    require(reader.read_next(out) && out.has_bid() && !out.has_ask() && out.reference_tick() == out.bid &&
            out.depth(14131) == 0, "One-sided market changed");
    require(!reader.read_next(out) && reader.position() == 1, "Read beyond EOF");
    Market market;
    reader.seek(market, 0);
    require(reader.step(market) && market.session_neutral_volume(14001) == 30 &&
            market.session_volume(14001, false) == 0, "Neutral prints counted as sells");
    std::array<std::int64_t, 2> neutral{};
    market.session_neutral_until(0, 14000, neutral);
    require(neutral[1] == 22, "Neutral volume leaked into earlier history");
    market.session_neutral_until(1, 14000, neutral);
    require(neutral[1] == 30, "Neutral volume missing from profile");
}

void check_paths() {
    Scratch temp;
    Recorder sink;
    Replay reader;
    for (const auto& path : {temp.root / "capture", temp.root / "capture.ddr.txt",
                             temp.root / "capture.csv", temp.root / "capture.events"}) {
        expect_error([&] { sink.startNew(path, "US.TEST"); }, ".ddr");
        expect_error([&] { reader.open(path); }, ".ddr");
        require(!fs::exists(path) && !sink.active(), "Rejected path left a file behind");
    }
    expect_error([&] { sink.startNew(temp.file, "bad symbol"); });
    require(!fs::exists(temp.file), "Rejected symbol left a file behind");
    sink.startNew(temp.file, "US.TEST");
    Recorder second;
    expect_error([&] { second.startNew(temp.file, "US.OTHER"); });
    require(sink.active() && !second.active(), "Concurrent writer replaced live recording");
    Column c;
    c.timestamp_ms = opening;
    c.trades = {{1234, 37, true}};
    sink.write(c);
    sink.stop();
    const auto bytes = fs::file_size(temp.file);
    expect_error([&] { sink.startNew(temp.file, "US.OTHER"); });
    require(!sink.active() && bytes == fs::file_size(temp.file), "Recording was overwritten");
    reader.open(temp.file);
    Column saved;
    require(reader.symbol() == "US.TEST" && reader.read_next(saved) && saved.trades == c.trades,
            "Rejected write damaged original recording");
    require(std::distance(fs::directory_iterator(temp.root), fs::directory_iterator()) == 1,
            "Recording depends on additional files");
}

void check_long_replay(bool detailed) {
    Scratch temp;
    if (detailed) temp.file.replace_extension(".DDR");
    Recorder sink;
    sink.startNew(temp.file, "US.TEST");
    Column row;
    row.bid = 100;
    row.bids[0] = 125;
    row.trades = {{100, 5, true}, {100, 3, false}, {100, 2, false, true}};
    if (detailed) {
        row.eventSource = EventSource::Futu;
        row.openBid = row.bid;
        row.events = {{1,1,100,0,0,0,'T',0}, {1,2,100,0,1,0,'T',0}, {9,3,100,0,2,0,'T',0}};
    }
    constexpr int count = Market::capacity + 2503;
    for (int i = 0; i < count; ++i) {
        row.timestamp_ms = opening + i * 100;
        if (detailed) row.events.back().sourceMs = row.timestamp_ms + 1;
        sink.write(row);
    }
    sink.stop();
    Replay reader;
    reader.open(temp.file);
    require(reader.hasEvents() == detailed, "Event stream type changed");
    Market market;
    for (int index : {count - 1, 0, 7200, 8500, 124, count - 1}) {
        reader.seek(market, index);
        if (detailed) require(market.at(index).events.back().sourceMs == opening + index * 100 + 1,
                              "Wrong event block after long seek");
        const auto retained = std::min(index + 1, Market::capacity);
        require(reader.position() == index && market.last() == index &&
                market.first() == index + 1 - retained && market.volume(100, true) == retained * 5,
                "Seek did not reconstruct the requested history window");
        require(market.session_volume(100, true) == (index + 1) * 5 &&
                market.session_volume(100, false) == (index + 1) * 3 &&
                market.session_neutral_volume(100) == (index + 1) * 2,
                "Seek did not reconstruct the full profile");
        std::array<Market::PriceVolume, 1> pair{};
        market.session_profile_until(market.first(), 100, pair);
        require(pair[0][0] == (market.first() + 1) * 3 && pair[0][1] == (market.first() + 1) * 5,
                "As-of profile after seek");
        if (index + 1 != count) {
            require(reader.step(market) && market.session_neutral_volume(100) == (index + 2) * 2,
                    "Resume after seek");
        }
    }
    require(!reader.step(market), "EOF should stop playback");
    expect_error([&] { reader.seek(market, count); });
    require(reader.position() == count - 1, "Invalid seek destroyed current state");
}

void check_cancel_open() {
    Scratch temp;
    Recorder sink;
    sink.startNew(temp.file, "US.TEST");
    Column c;
    c.trades = {{14000, 33, true}};
    for (int i = 0; i < 10; ++i) {
        c.timestamp_ms = opening + 100 * i;
        sink.write(c);
    }
    sink.stop();
    Replay reader;
    Market market;
    reader.open(temp.file);
    reader.seek(market, 4);
    std::stop_source cancelled;
    cancelled.request_stop();
    expect_error([&] { reader.open(demo, cancelled.get_token()); }, "取消");
    require(reader.symbol() == "US.TEST" && reader.size() == 10 && reader.position() == 4,
            "Cancelled import replaced existing index or cursor");
    require(reader.step(market) && market.timestamp_ms(5) == opening + 500,
            "Could not continue replay after cancellation");
    reader.open(demo);
    require(reader.position() == -1 && reader.size() == 750, "Cancellation affected later import");
}

void check_events() {
    Scratch temp;
    Recorder sink;
    sink.startNew(temp.file, "US.NVDA");
    Column c;
    c.timestamp_ms = opening;
    c.eventSource = bm::EventSource::Futu;
    c.openBid = 100; c.openAsk = 105;
    c.bid = 101; c.ask = 110;
    c.bids[0] = 81; c.asks[0] = 50;
    c.extra_asks = {{1000,300.f}};
    c.trades = {{101,55,false}};
    c.events = {
        {0,0,101,110,-1,4,'L',0},
        {0,UINT64_MAX,101,110,0,4,'T',1760000000000LL},
        {99999999,0,101,110,-1,5,'L',0}
    };
    c.changes = {{100,40,0,true}, {105,10,0,false}, {101,0,80,true},
                 {110,0,50,false}, {101,80,81,true}};
    const auto observed = c;
    sink.write(c);
    c.timestamp_ms += 100;
    c.openBid = c.bid; c.openAsk = c.ask;
    c.trades.clear(); c.events.clear(); c.changes.clear();
    sink.write(c); // A silent but fully observed interval.
    c.timestamp_ms += 100;
    c.bid = 100; c.ask = 101;
    c.bids[0] = 42; c.asks[0] = 5;
    c.events = {{33,0,100,101,-1,4,'L',0}};
    c.changes = {{101,81,0,true}, {110,50,0,false}, {100,0,42,true}, {101,0,5,false}};
    sink.write(c);
    c.timestamp_ms += 300;
    c.openBid = c.bid = 99; c.openAsk = c.ask;
    c.events.clear(); c.changes.clear();
    sink.write(c); // A real gap resets continuity.
    sink.stop();
    Replay reader;
    reader.open(temp.file);
    require(reader.hasEvents() && reader.warning().empty() && reader.size()==6, "Event recording rejected");
    Market m;
    reader.seek(m,5);
    const auto& first = m.at(0);
    require(first.eventSource == EventSource::Futu && first.events == observed.events &&
            first.trades == observed.trades && first.changes == observed.changes &&
            first.depthAt(100,0)==40 && first.depthAt(101,2)==80 && first.depthAt(101,3)==81 &&
            first.depthAt(1000,0)==300 && first.eventCount(0)==2, "Event timing, reversal or payload");
    require(m.at(1).detailed() && m.at(1).events.empty() && m.at(1).depth(101)==81 &&
            m.at(2).depthAt(101,0)==81 && m.at(2).depthAt(101,1)==5 &&
            m.at(3).detailed() && m.at(4).events.empty() && !m.at(3).has_bid() &&
            !m.at(3).has_ask() && m.at(4).trades.empty() && m.at(5).openBid==99,
            "Side switch, silent frame or gap");
    for (int i : {5, 0, 3, 2, 1}) {
        reader.seek(m, i);
        require(m.session_volume(101, false) == 55 && m.timestamp_ms(i) == opening + i * 100,
                "Inconsistent event replay after seek");
    }
    require(reader.step(m) && m.at(2).changes.size()==4 && m.at(2).openAsk==110, "Resume event seek");
}

void check_gaps() {
    Scratch temp;
    Recorder sink;
    sink.startNew(temp.file, "US.TEST");
    Column c;
    c.timestamp_ms = opening + 100;
    c.trades = {{14001,100,true}, {14000,20,false}};
    sink.write(c);
    c.timestamp_ms += 300000;
    c.trades = {{14000,15,false,true}};
    sink.write(c);
    c.timestamp_ms = opening + 86400100;
    c.trades = {{14002,10,false}};
    sink.write(c);
    sink.stop();

    Replay reader;
    reader.open(temp.file);
    require(reader.size() == 3002 && !reader.warning().empty(), "Overnight gap warning");
    Market market;
    reader.seek(market, 3001);
    require(market.timestamp_ms(0) == opening + 100 && market.timestamp_ms(3001) == opening + 86400100 &&
            market.session_neutral_volume(14000) == 15 && market.at(0).trades.size() == 2 &&
            market.at(1).trades.empty() && market.center_tick(1) == 14000 &&
            market.timestamp_ms(10) - market.timestamp_ms(0) == 1000, "Empty clock interval");
    for (auto i = market.first(); i <= market.last(); ++i)
        require(!market.at(i).has_bid() && !market.at(i).has_ask(), "Invented depth in trades-only data");
}

void check_integrity() {
    Scratch temp;
    Recorder sink;
    sink.startNew(temp.file, "US.TEST");
    Column c;
    c.trades = {{14000,1,true}};
    for (int i = 0; i < 301; ++i) {
        c.timestamp_ms = opening + i*100;
        sink.write(c);
    }
    sink.stop();
    Replay reader;
    Market market;
    reader.open(demo);
    reader.seek(market, 4);
    const auto size = fs::file_size(temp.file);
    {
        std::fstream file(temp.file, std::ios::binary | std::ios::in | std::ios::out);
        file.seekg(-1, std::ios::end);
        const auto byte = file.get();
        file.seekp(-1, std::ios::end);
        file.put(static_cast<char>(byte ^ 1));
        require(file.good(), "Could not damage final block for test");
    }
    expect_error([&] { reader.open(temp.file); });
    require(reader.size() == 750 && reader.position() == 4 && reader.step(market),
            "Damaged import lost previous playback");
    fs::resize_file(temp.file, size - 1);
    reader.open(temp.file);
    require(reader.size() == 300 && !reader.warning().empty(), "Partial final block was not reported");
    reader.seek(market, 299);
    require(market.session_volume(14000, true) == 300 && !reader.step(market),
            "Incomplete block changed the recovered profile");
}

void check_rejected_input() {
    Scratch temp;
    Recorder sink;
    sink.startNew(temp.file, "US.TEST");
    Column c;
    c.timestamp_ms = opening;
    c.openBid = c.bid = 100;
    c.bids[0] = 20;
    c.openAsk = c.ask = 101;
    c.asks[0] = 30;
    c.extra_asks = {{900, 400.f}};
    c.eventSource = EventSource::Futu;
    sink.write(c);
    c.timestamp_ms += 1;
    expect_error([&] { sink.write(c); });
    c.timestamp_ms = opening + 100;
    c.throughNs = 500;
    expect_error([&] { sink.write(c); });
    c.throughNs = Column::durationNs;
    c.bids[0] = 1.5f;
    expect_error([&] { sink.write(c); });
    c.bids[0] = 20;
    // A distant level cannot change silently, even if the best quotes match.
    c.extra_asks[0].second = 401;
    expect_error([&] { sink.write(c); });
    sink.stop();
    Replay reader;
    reader.open(temp.file);
    Column valid;
    require(reader.size() == 1 && reader.read_next(valid) && valid.depth(900) == 400,
            "Rejected input changed the preceding valid interval");
}
} // namespace

int main() {
    try {
        check_demo();
        check_snapshots();
        check_paths();
        check_long_replay(false);
        check_long_replay(true);
        check_cancel_open();
        check_events();
        check_gaps();
        check_integrity();
        check_rejected_input();
        std::cout << "DDR recording, replay, event order, long seeks and validation passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
