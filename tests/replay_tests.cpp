#include "test_market.hpp"
#include "replay.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
namespace fs = std::filesystem;
using bm::Market;
using bm::Column;
using bm::Replay;
using bm::Recorder;

void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

struct Scratch {
    fs::path root = fs::temp_directory_path() / ("DepthDesk-tests-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path file = root / L"录制与回放.csv";
    fs::path ledger = root / L"录制与回放.prints.csv";
    fs::path events = root / L"录制与回放.events";
    Scratch() { require(fs::create_directory(root), "Cannot create test directory"); }
    ~Scratch() {
        std::error_code ec;
        fs::remove(file, ec);
        fs::remove(ledger, ec);
        fs::remove(events, ec);
        fs::remove(root, ec);
    }
    void write(std::string_view data) const {
        std::ofstream out(file, std::ios::binary);
        out << data;
        out.close();
        require(out.good(), "Cannot write test fixture");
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

void check_examples() {
    Market market = bm::test::TestMarket{};
    require(market.timestamp_ms(0) == bm::test::TestMarket::open_ms &&
            market.timestamp_ms(10) - market.timestamp_ms(0) == 1000, "Demo wall clock");
    Replay reader;
    reader.open("tests/fixtures/NVDA-demo.csv");
    require(reader.symbol() == "US.NVDA" && reader.size() == 750 && reader.position() == -1,
            "Demo file identity");
    reader.seek(market, 749);
    require(market.at(0).bids[47] > 0 && market.at(0).bids[48] == 0, "Recorded depth window");
    reader.open("tests/fixtures/top-of-book.csv");
    require(reader.size() == 10 && reader.timestamp_ms(0) == bm::test::TestMarket::open_ms, "Simple CSV time");
    reader.seek(market, 0);
    const auto& first = market.at(0);
    require(first.bid == 14000 && first.ask == 14001 && first.depth(14000) == 300 &&
            first.depth(14001) == 80 && first.depth(13999) == 0, "Closing quote or spurious depth");
    require(first.trades.size() == 2 && first.trades[0].buy && first.trades[0].size == 20 &&
            !first.trades[1].buy && first.trades[1].size == 40, "Same-bin print order");
    require(reader.step(market) && reader.position() == 1 && market.last() == 1, "Single step");
    reader.seek(market, 4);
    require(market.session_neutral_volume(14001) == 30 && market.session_volume(14001, false) == 0,
            "Neutral prints counted as sells");
    std::array<std::int64_t, 2> neutral{};
    market.session_neutral_until(3, 14000, neutral);
    require(neutral[1] == 0, "Neutral volume leaked into earlier history");
    market.session_neutral_until(4, 14000, neutral);
    require(neutral[1] == 30, "Neutral volume missing from profile");
    reader.open("tests/fixtures/multi-level.csv");
    reader.seek(market, 2);
    require(market.at(0).depth(13998) == 80 && market.at(0).depth(13999) == 0 &&
            market.at(2).depth(13998) == 0 && market.at(2).depth(13997) == 90,
            "Sparse gaps must not create resting orders");
    reader.open("tests/fixtures/trades-only.csv");
    reader.seek(market, reader.size() - 1);
    require(reader.size() == 31 && market.at(0).trades.size() == 2, "Sparse print timeline");
    for (auto i = market.first(); i <= market.last(); ++i)
        require(!market.at(i).has_bid() && !market.at(i).has_ask(), "Invented depth in trades-only data");
    require(market.at(1).trades.empty() && market.center_tick(1) == 14000 &&
            market.timestamp_ms(10) - market.timestamp_ms(0) == 1000, "Empty clock interval");
}

void check_round_trip() {
    Scratch temp;
    Column row;
    row.timestamp_ms = bm::test::TestMarket::open_ms;
    row.bid = 14000;
    row.ask = 14003;
    row.bids[0] = 500;
    row.asks[0] = 50;
    row.bids[127] = 137;
    row.extra_bids = {{12000, 41.f}, {13872, 42.f}};
    row.extra_asks = {{14131, 60.f}, {14888, 200.f}};
    row.trades = {{14000, 10, false}, {14003, 15, true}, {14001, 22, false, true}};
    Recorder sink;
    sink.start(temp.file, "US.NVDA");
    sink.write(row);
    expect_error([&] { sink.write(row); });
    row.timestamp_ms += 100;
    row.trades.clear();
    row.ask = 0;
    row.asks.fill(0);
    row.extra_asks.clear();
    sink.write(row);
    sink.stop();
    sink.stop();
    require(!sink.active(), "Stop must close the file");
    Replay reader;
    reader.open(temp.file);
    require(reader.size() == 2 && reader.warning().empty() && !reader.hasEvents() &&
            !fs::exists(temp.events), "Complete snapshot recording");
    Column out;
    require(reader.read_next(out) && out.depth(13873) == 137 && out.depth(13872) == 42 &&
            out.depth(12000) == 41 && out.depth(14131) == 60 && out.depth(14888) == 200,
            "Extended ladder changed in recording");
    require(out.trades.size() == 3 && out.trades.back().neutral && out.trades.back().size == 22,
            "Trade order and side in recording");
    require(reader.read_next(out) && out.has_bid() && !out.has_ask() && out.reference_tick() == out.bid,
            "One-sided market changed in recording");
    require(!reader.read_next(out) && reader.position() == 1, "Read beyond EOF");
    reader = Replay{};
    std::ofstream(temp.file, std::ios::app | std::ios::binary) << "2026-01-05 09:30:00.200,US.NV";
    reader.open(temp.file);
    require(reader.size() == 2 && !reader.warning().empty(), "Incomplete recording tail not reported");
}

void check_exclusive_recording() {
    Scratch temp;
    Recorder sink;
    for (const auto& occupied : {temp.file, temp.events, temp.ledger}) {
        std::ofstream(occupied, std::ios::binary) << "keep";
        expect_error([&] { sink.startNew(temp.file, "US.NVDA"); });
        require(!sink.active() && (occupied == temp.file || !fs::exists(temp.file)),
                "Rejected recording left a CSV behind");
        std::ifstream input(occupied, std::ios::binary);
        std::string content;
        std::getline(input, content);
        require(content == "keep" && fs::file_size(occupied) == 4, "Existing file was overwritten");
        input.close();
        fs::remove(occupied);
    }

    sink.startNew(temp.file, "US.NVDA");
    Recorder concurrent;
    expect_error([&] { concurrent.startNew(temp.file, "US.NVDA"); });
    Column c;
    c.timestamp_ms = bm::test::TestMarket::open_ms;
    c.eventSource = bm::EventSource::Futu;
    c.openBid = c.bid = 14000;
    c.bids[0] = 100;
    c.trades = {{14000, 9, false}};
    c.events = {{200, 11, 14000, 0, 0, 0, 'T', 0}};
    sink.write(c);
    c.timestamp_ms += Market::interval_ms;
    c.trades.clear();
    c.events.clear();
    sink.write(c);
    sink.stop();
    Replay replay;
    replay.open(temp.file);
    Column row;
    require(!sink.active() && !concurrent.active() && replay.hasEvents() && replay.warning().empty() &&
            replay.size() == 2 && replay.read_next(row) && row.events.size() == 1 &&
            row.events.front().offsetNs == 200 && row.trades.at(0).size == 9 &&
            replay.read_next(row) && row.events.empty() && row.timestamp_ms == c.timestamp_ms,
            "Exclusive recording did not preserve the event stream");
}

void check_long_replay() {
    Scratch temp;
    Recorder sink;
    sink.start(temp.file, "US.TEST");
    Column row;
    row.bid = 100;
    row.bids[0] = 125;
    row.trades = {{100, 5, true}, {100, 3, false}, {100, 2, false, true}};
    constexpr int count = Market::capacity + 2503;
    for (int i = 0; i < count; ++i) {
        row.timestamp_ms = bm::test::TestMarket::open_ms + i * 100;
        sink.write(row);
    }
    sink.stop();
    Replay reader;
    reader.open(temp.file);
    Market market;
    for (int index : {count - 1, 0, 7200, 8500, 124, count - 1}) {
        reader.seek(market, index);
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
    Replay reader;
    Market market;
    reader.open("tests/fixtures/top-of-book.csv");
    reader.seek(market, 4);
    std::stop_source cancelled;
    cancelled.request_stop();
    expect_error([&] { reader.open("tests/fixtures/NVDA-demo.csv", cancelled.get_token()); }, "回放索引已取消");
    require(reader.symbol() == "NVDA" && reader.size() == 10 && reader.position() == 4,
            "Cancelled import replaced the existing index or cursor");
    require(reader.step(market) && market.timestamp_ms(5) == bm::test::TestMarket::open_ms + 500,
            "Could not continue the original replay after cancellation");
    std::stop_source fresh;
    reader.open("tests/fixtures/NVDA-demo.csv", fresh.get_token());
    require(reader.position() == -1 && reader.size() == 750, "Cancellation affected a later import");
}

void check_print_audit() {
    Scratch temp;
    temp.write("timestamp,symbol,bids,asks,trades,end\n"
               "2026-06-12 09:31:05.800,SOXL,219.48:100,220.23:201,219.87:100:N|219.68:9:B,OK\n"
               "2026-06-12 09:31:06.000,SOXL,219.48:100,220.23:101,,OK\n"
               "2026-06-12 09:31:06.100,SOXL,219.47:1,220.15:27,219.48:2:S,OK\n");
    const std::string header = "timestamp,price,shares,side,bid,ask,type,seq,match,frame,csv_price,symbol\n";
    const std::string prefix = header +
        "2026-06-12 09:31:05.812345678,219.8650,100,N,,219.6800,P,10,55,2026-06-12 09:31:05.800,219.87,SOXL\n"
        "2026-06-12 09:31:05.812345678,219.6800,9,B,219.4800,219.6800,E,11,56,2026-06-12 09:31:05.800,219.68,SOXL\n";
    const std::string last =
        "2026-06-12 09:31:06.199999999,219.4849,2,S,219.4800,,C,12,18446744073709551615,2026-06-12 09:31:06.100,219.48,SOXL\n";
    const auto write = [&](const std::string& text) {
        std::ofstream f(temp.ledger, std::ios::binary);
        f << text;
        f.close();
        require(f.good(), "Cannot write print fixture");
    };
    Replay reader;
    Column c;
    reader.open(temp.file);
    require(reader.warning().empty() && reader.read_next(c) && c.prints.empty(), "Missing ledger is optional");
    write(prefix + last);
    reader.open(temp.file);
    require(reader.warning().empty() && reader.read_next(c) && c.prints.size() == 2, "Valid ledger rejected");
    const auto& first = c.prints.front();
    require(first.offsetNs == 12345678 && first.bid == 0 && first.ask == 2196800 &&
            first.type == 'P' && first.subcent == -50 && first.sequence == 10 && first.match == 55 &&
            c.prints[1].type == 'E' && c.prints[1].subcent == 0, "Incorrect print details");
    Market m;
    fs::remove(temp.ledger);
    reader.seek(m, 3);
    require(m.at(0).prints.size() == 2 && m.at(1).prints.empty() && m.at(2).prints.empty() &&
            m.at(3).prints.size() == 1 && m.at(3).prints.front().subcent == 49 &&
            m.at(3).prints.front().offsetNs == 99999999 && m.at(3).prints.front().match == UINT64_MAX,
            "Ledger gaps, seek or file mutation");
    reader.seek(m, 2);
    require(reader.step(m) && m.at(3).prints.front().sequence == 12, "Resume lost matched print");

    const auto invalid = [&](const std::string& text) {
        write(text);
        reader.open(temp.file);
        require(reader.warning().find("逐笔核对表") != std::string::npos, "Invalid ledger accepted");
        reader.seek(m, 3);
        require(m.at(0).prints.empty() && m.at(3).prints.empty() &&
                m.at(0).trades.size() == 2 && m.at(3).trades[0].size == 2,
                "Partially applied ledger or modified original trades");
    };
    invalid(prefix);
    invalid(prefix + last + last);
    invalid(prefix + std::string(600, '0'));
    const auto mismatch = [&](std::string_view old, std::string_view replacement) {
        std::string data = prefix + last;
        data.replace(data.rfind(old), old.size(), replacement);
        invalid(data);
    };
    mismatch("csv_price", "price");
    mismatch("SOXL", "SOXX");
    mismatch(".100,", ".000,");
    mismatch(".199999999", ".200000000");
    mismatch(".812345678", ".812345677");
    mismatch("219.4849", "219.4850");
    mismatch("219.48,", "219.49,");
    mismatch(",2,S,", ",3,S,");
    mismatch(",2,S,", ",2,B,");
    mismatch(",C,12,", ",X,12,");
    mismatch(",C,12,", ",C,11,");
    mismatch("18446744073709551615", "18446744073709551616");
}

void check_events() {
    Scratch temp;
    Recorder sink;
    sink.start(temp.file, "US.NVDA");
    Column c;
    c.timestamp_ms = bm::test::TestMarket::open_ms;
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
    constexpr int f2 = 17 + 24 + 3*37 + 5*13;
    constexpr int f3 = f2 + 24;
    const auto original = [&] {
        std::ifstream f(temp.events, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f), {});
    }();
    require(original.starts_with("DDEVT001US.NVDA") && original[16] == 2 &&
            original.size() == f3 + 24 + 37 + 4*13 + 24, "Event file format");
    expect_error([&] { sink.start(temp.file,"US.NVDA"); }, "逐事件");
    Replay reader;
    reader.open(temp.file);
    require(reader.hasEvents() && reader.warning().empty() && reader.size()==6, "Event recording rejected");
    Market m;
    reader.seek(m,5);
    const auto& first = m.at(0);
    require(first.eventSource == bm::EventSource::Futu && first.events.size()==3 &&
            first.events[1].sequence == UINT64_MAX && first.events[1].sourceMs == 1760000000000LL &&
            first.depthAt(100,0)==40 && first.depthAt(101,2)==80 && first.depthAt(101,3)==81 &&
            first.depthAt(1000,0)==300 && first.eventCount(0)==2, "Event timing, reversal or payload");
    require(m.at(1).detailed() && m.at(1).events.empty() && m.at(2).depthAt(101,0)==81 &&
            m.at(2).depthAt(101,1)==5 && m.at(3).detailed() && m.at(4).events.empty() &&
            m.at(3).bid==0 && m.at(3).ask==0 && m.at(4).trades.empty() &&
            m.at(5).detailed() && m.at(5).openBid==99, "Side switch, silent frame or gap");
    reader.seek(m,1);
    require(reader.step(m) && m.at(2).changes.size()==4 && m.at(2).openAsk==110, "Resume event seek");
    auto invalid = [&](std::string bytes) {
        reader = Replay{};
        std::ofstream(temp.events, std::ios::binary) << bytes;
        reader.open(temp.file);
        reader.seek(m,5);
        require(!reader.hasEvents() && reader.warning().find("逐事件") != std::string::npos &&
                !m.at(0).detailed() && m.at(0).events.empty() && m.at(0).changes.empty() &&
                m.at(0).trades.at(0).size==55 && m.at(2).ask==101,
                "Bad event file should be ignored entirely");
    };
    invalid(original.substr(0,original.size()-1));
    invalid(original+"x");
    for (int index : {0,8,16,17,17+8,17+19,17+24+12,17+24+28,
                      17+24+3*37+12, f2+8, f3+24+37+4, f3+24+37+2*13+8}) {
        auto bytes = original;
        bytes[index] = '\x7f';
        invalid(bytes);
    }
    reader = Replay{};
    std::ofstream(temp.events,std::ios::binary) << original;
    std::string csv;
    {
        std::ifstream f(temp.file,std::ios::binary);
        csv.assign(std::istreambuf_iterator<char>(f), {});
    }
    // Change a distant level with no corresponding delta. BBO still matches.
    csv.replace(csv.find("10.00:300",csv.find("10.00:300")+1),9,"10.00:301");
    temp.write(csv);
    invalid(original);
}

void check_event_print_link() {
    Scratch temp;
    Column c;
    c.timestamp_ms = bm::test::TestMarket::open_ms;
    c.eventSource = bm::EventSource::Nasdaq;
    c.openBid = c.bid = 21948;
    c.openAsk = c.ask = 21968;
    c.bids[0] = 100;
    c.asks[0] = 11;
    c.trades = {{21968,9,true}, {21958,25,false,true}};
    c.events = {{1,5,21948,21968,0,1,'E',0}, {2,6,21948,21968,1,1,'P',0}};
    c.changes = {{21968,20,11,false}};
    Recorder sink;
    sink.start(temp.file,"SOXL");
    sink.write(c);
    sink.stop();
    Replay reader;
    reader.open(temp.file);
    Column out;
    require(reader.hasEvents() && reader.read_next(out) && out.prints.empty() &&
            out.events.size()==2 && out.depthAt(21968,0)==20 && out.depthAt(21968,1)==11,
            "Nasdaq event tape must also work without an execution ledger");
    const std::string ledger =
        "timestamp,price,shares,side,bid,ask,type,seq,match,frame,csv_price,symbol\n"
        "2026-01-05 09:30:00.000000001,219.6800,9,B,219.4800,219.6800,E,5,11,2026-01-05 09:30:00.000,219.68,SOXL\n"
        "2026-01-05 09:30:00.000000002,219.5800,25,N,219.4800,219.6800,P,6,12,2026-01-05 09:30:00.000,219.58,SOXL\n";
    std::ofstream(temp.ledger, std::ios::binary) << ledger;
    reader.open(temp.file);
    require(reader.hasEvents() && reader.read_next(out) && out.prints.size()==2 &&
            out.events[1].sequence==out.prints[1].sequence, "Did not link matching Nasdaq ledger");
    auto mismatch = [&](std::string_view value, std::string_view replacement) {
        auto test = ledger;
        test.replace(test.rfind(value), value.size(), replacement);
        std::ofstream(temp.ledger, std::ios::binary) << test;
        reader.open(temp.file);
        require(!reader.hasEvents() && reader.warning().find("逐事件")!=std::string::npos &&
                reader.read_next(out) && out.prints.size()==2 && out.trades.size()==2 && out.events.empty(),
                "Did not detect inconsistent ledger and events");
    };
    mismatch(",P,6,", ",P,7,");
    mismatch(".000000002", ".000000003");
    mismatch("219.4800", "219.4700");
}

// Optional local files exercise the real import path without requiring any
// downloaded market data in CTest.
void verify_print_file(const fs::path& path) {
    Replay reader;
    reader.open(path);
    if (!reader.warning().empty()) throw std::runtime_error(reader.warning());
    const bool details = fs::exists(fs::path(path).replace_extension(".events"));
    require(reader.hasEvents() == details, "Event file discovery");
    Column frame;
    std::uint64_t sequence = 0;
    std::size_t count = 0, events = 0;
    std::int64_t lastFrame = -1;
    while (reader.read_next(frame)) {
        require(frame.prints.size() == frame.trades.size(), "Unverified frame");
        require(frame.detailed() == details, "Partial event attachment");
        for (const auto& e : frame.events) {
            ++events;
            if (e.tradeIndex < 0) continue;
            const auto& print = frame.prints.at(e.tradeIndex);
            require(e.sequence == print.sequence && e.kind == print.type && e.offsetNs == print.offsetNs,
                    "Mismatched trade and event");
        }
        for (const auto& info : frame.prints) {
            require(info.sequence > sequence, "Unexpected sequence after reading");
            ++count;
            sequence = info.sequence;
            lastFrame = reader.position();
        }
    }
    require(count > 0, "No verified prints");
    Market market;
    reader.seek(market, lastFrame);
    const auto& prints = market.at(lastFrame).prints;
    require(!prints.empty() && prints.back().sequence == sequence, "Seek lost execution details");
    require(market.at(lastFrame).detailed()==details, "Seek lost event data");
    std::cout << path.filename().string() << " verified " << count << " prints, " << events << " events.\n";
}

void check_imports() {
    Scratch temp;
    temp.write("\xEF\xBB\xBF"
               "code,name,time,price,volume,turnover,ticker_direction,sequence,type,exchange\r\n"
               "US.NVDA,\"Company, Inc\",2026-01-05 09:30:00:125,140.0100,100.0,,BUY,1,,\r\n"
               "US.NVDA,X,2026-01-05 09:35:00:100,140.00,15,,NEUTRAL,2,,\r\n"
               "US.NVDA,X,2026-01-06 09:30:00:100,140.02,10,,SELL,3,,");
    Replay file;
    file.open(temp.file);
    require(file.size() == 3002 && !file.warning().empty(), "Overnight gap warning");
    Market market;
    file.seek(market, 3001);
    require(market.timestamp_ms(0) == bm::test::TestMarket::open_ms + 100 &&
            market.timestamp_ms(3001) == bm::test::TestMarket::open_ms + 86400100 &&
            market.session_neutral_volume(14000) == 15 && market.at(0).trades[0].size == 100,
            "BOM, time, fractional display of integral shares or aliases");
    file = Replay{};
    const std::string header = "timestamp,symbol,price,volume,direction\n";
    const std::string first = "2026-01-05 09:31:00,ABC,140.00,20,BUY\n";
    for (const auto* bad : {
        "2026-01-05 09:30:00,ABC,140.00,12,B", "2026-02-29 09:32:00,ABC,140.00,12,S",
        "2026-01-05 09:31:00,XYZ,140.00,12,B", "2026-01-05 09:32:00,ABC,140.001,12,B",
        "2026-01-05 09:32:00,ABC,140.00,12.1,B", "2026-01-05 09:32:00,ABC,140.00,12,X",
        "2026-01-05 09:32:00,ABC,140.00,12", "2026-01-05 09:32:00,ABC,NaN,12,B"}) {
        temp.write(header + first + bad);
        expect_error([&] { file.open(temp.file); }, "第 3 行");
    }
    temp.write("timestamp,symbol,open,high,low,close,volume\n");
    expect_error([&] { file.open(temp.file); }, "第 1 行");
    const std::string book = "timestamp,symbol,bids,asks,trades,end\n2026-01-05 09:31:00,ABC,";
    for (const auto* bad : {"140:1|140:2,141:3,,OK\n", "140:1,139:2,,OK\n", "140:1,141:3,,\n",
                           "140:1|142:2,143:4,,OK\n", "140:1,141:3,140:0:B,OK\n"}) {
        temp.write(book + bad);
        expect_error([&] { file.open(temp.file); }, "第 2 行");
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        check_examples();
        check_round_trip();
        check_exclusive_recording();
        check_long_replay();
        check_cancel_open();
        check_print_audit();
        check_events();
        check_event_print_link();
        check_imports();
        for (int i = 1; i < argc; ++i) verify_print_file(argv[i]);
        std::cout << "CSV, timestamps, recording, neutral trades, long seeks and validation passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
