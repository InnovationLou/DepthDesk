#include "recording.hpp"

#include <chrono>
#include <fstream>
#include <iostream>

namespace {
namespace fs = std::filesystem;
using bm::Column;
using bm::EventSource;
using bm::recording::Reader;
using bm::recording::Writer;
using Seq = std::int64_t;
constexpr Seq start = 1'767'605'400'000LL;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class F> void rejects(F f, const char* message) {
    try { f(); } catch (const std::exception&) { return; }
    throw std::runtime_error(message);
}

struct Scratch {
    fs::path dir = fs::temp_directory_path() / ("depthdesk-ddr-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path file = dir / "capture.ddr";
    Scratch() { require(fs::create_directory(dir), "Cannot create scratch directory"); }
    ~Scratch() {
        std::error_code ec;
        fs::remove(file, ec);
        fs::remove(dir, ec);
    }
};

// The opening quantity is not present in the closing snapshot. The second
// change at the same price must see the intermediate quantity, even at t=0.
Column observed(int i) {
    Column c;
    c.eventSource = EventSource::Futu;
    c.timestamp_ms = start + 100LL * i;
    c.openBid = c.bid = 10000;
    c.openAsk = c.ask = 10002;
    c.bids[0] = static_cast<float>(501 + i);
    c.asks[0] = 7;
    c.extra_bids = {{9800, 45.f}};
    c.extra_asks = {{10200, 98.f}};
    c.changes = {{10000,500+i,6,true}, {10000,6,501+i,true}};
    c.trades = {{10001,5,true}, {10000,3,false}, {10002,7,false,true}};
    c.events = {{0,0,10000,10002,-1,1,'L',0},
                {0,UINT64_MAX,10000,10002,0,1,'T',start+i},
                {0,2,10000,10002,-1,2,'L',0},
                {8,3,10000,10002,1,2,'T',start+i},
                {99999999,4,10000,10002,2,2,'T',start+i}};
    return c;
}

void roundTrip() {
    Scratch temp;
    Writer out;
    const std::string symbol = "US.ABCDEFGHIJKLMNOPQRSTUVWXYZ123";
    out.open(temp.file, symbol);
    for (int i = 0; i < 605; ++i) out.write(observed(i));
    out.close();
    const auto bytes = fs::file_size(temp.file);
    rejects([&]{ out.open(temp.file, symbol); }, "Auto recording overwrote existing file");
    require(fs::file_size(temp.file) == bytes, "Rejected opens changed original");
    Reader in;
    in.open(temp.file);
    require(in.hasEvents() && in.size() == 605 && in.symbol() == symbol && in.warning().empty(),
            "Wrong recording metadata");
    for (const int i : {600, 300, 301, 299, 0, 604}) {
        const auto c = in.read(i);
        require(c.timestamp_ms == start + i*100 && in.timestamp_ms(i) == c.timestamp_ms &&
                c.openBid == 10000 && c.openAsk == 10002 && c.changes.size() == 2 &&
                c.changes[0].before == 500+i && c.changes[1].before == 6 && c.depth(10000) == 501+i &&
                c.depth(9800) == 45 && c.depth(10200) == 98, "Checkpoint reconstruction failed");
        require(c.events.size() == 5 && c.events[1].offsetNs == 0 && c.events[1].sequence == UINT64_MAX &&
                c.events[1].sourceMs == start+i && c.events[2].kind == 'L' && c.events[2].changeEnd == 2 &&
                c.events.back().offsetNs == 99999999 && c.trades.size() == 3 && c.trades[0].buy &&
                !c.trades[1].buy && !c.trades[1].neutral && c.trades[2].neutral,
                "Receive order, sequence or ticker direction changed");
    }
    rejects([&]{ (void)in.read(-1); }, "Negative index accepted");
    rejects([&]{ (void)in.timestamp_ms(in.size()); }, "End index accepted");
    std::stop_source stop;
    stop.request_stop();
    rejects([&]{ in.open(temp.file, stop.get_token()); }, "Cancelled open succeeded");
    require(in.read(300).changes.front().before == 800, "Cancelled open lost prior reader");
}

void gapAndSnapshots() {
    Scratch temp;
    Writer out;
    out.open(temp.file, "A");
    Column c;
    c.timestamp_ms = start;
    c.bid = 1023;
    c.bids.front() = 4;
    out.write(c);
    c.timestamp_ms += 300;
    c.bid = 0;
    c.bids.front() = 0;
    c.trades.push_back({1023, 15, false, true});
    out.write(c);
    c.timestamp_ms += 3'600'000;
    out.write(c);
    out.close();
    Reader in;
    in.open(temp.file);
    require(in.size() == 5 && !in.warning().empty() && !in.hasEvents() &&
            in.read(0).depth(1023) == 4 && !in.read(1).has_bid() && in.read(2).gap_center == 1023 &&
            in.timestamp_ms(2) == start+200 && in.read(3).trades.front().neutral &&
            in.timestamp_ms(4) == c.timestamp_ms, "Gap, one-sided or ticker-only snapshot lost");
}

void silentIntervals() {
    Scratch temp;
    Writer out;
    out.open(temp.file, "US.TEST");
    Column c = observed(0);
    c.events.clear();
    c.changes.clear();
    c.trades.clear();
    c.bids[0] = 500;
    for (int i = 0; i <= 607; ++i) {
        c.timestamp_ms = start + i*100;
        if (i == 325) {
            auto active = observed(0);
            active.timestamp_ms = c.timestamp_ms;
            out.write(active);
            c.bids[0] = 501;
            continue;
        }
        if (i == 400) c.events = {{18,0,10000,10002,-1,0,'L',0}};
        c.gap_center = i == 401 ? 10001 : 0;
        out.write(c);
        c.events.clear();
    }
    // 608 and 610 are actual breaks; 609 is an explicitly empty interval.
    c = {};
    c.eventSource = EventSource::Futu;
    c.timestamp_ms = start + 60900;
    c.gap_center = 9899;
    out.write(c);
    c.gap_center = 0;
    c.openAsk = c.ask = 10003;
    c.asks[0] = 42;
    for (int i = 611; i <= 925; ++i) {
        c.timestamp_ms = start + i*100;
        out.write(c);
    }
    out.close();

    // The first 300 frames store just four checkpoint levels and a terminator.
    // Check the raw length because Zstd also compresses repeated zero bytes.
    std::ifstream file(temp.file, std::ios::binary);
    file.seekg(44 + 24);
    require(file.get() == 36 && file.get() == 0 && file.get() == 0 && file.get() == 0,
            "Silent block stored per-frame data");
    Reader in;
    in.open(temp.file);
    require(in.size() == 926 && in.hasEvents() && in.warning().empty(), "Silent interval count changed");
    for (int i : {925, 611, 911, 924}) {
        const auto silent = in.read(i);
        require(silent.openAsk == 10003 && silent.depth(10003) == 42 && !silent.has_bid() &&
                silent.timestamp_ms == start+i*100 && silent.events.empty(),
                "Trailing silent intervals lost the one-sided book");
    }
    for (int i : {607, 299, 0, 300, 324, 326, 399, 599}) {
        const auto silent = in.read(i);
        require(silent.depth(10000) == (i < 325 ? 500 : 501) && silent.openBid == 10000 &&
                silent.depth(9800) == 45 && silent.depth(10200) == 98 && silent.changes.empty() &&
                silent.events.empty() && silent.trades.empty(), "Silent interval changed the observed book");
    }
    require(in.read(325).trades.size() == 3 && in.read(400).events.size() == 1 &&
            in.read(401).gap_center == 10001, "Sparse frame number or unchanged push lost");
    require(!in.read(608).has_bid() && !in.read(608).has_ask() && in.read(609).gap_center == 9899 &&
            !in.read(610).has_ask(), "Observed silence spilled into an unobserved gap");
}

void largeIntervals() {
    Scratch temp;
    Writer out;
    out.open(temp.file, "US.TEST");
    Column c;
    c.timestamp_ms = start;
    c.eventSource = EventSource::Futu;
    c.bid = c.openBid = 100;
    c.bids[0] = 1;
    c.changes.reserve(Column::max_changes);
    for (int i = 0; i < Column::max_changes; ++i)
        c.changes.push_back({100,1+i%2,2-i%2,true});
    c.events = {{25,0,100,0,-1,Column::max_changes,'L',0}};
    out.write(c);
    const auto header = fs::file_size(temp.file);
    c.timestamp_ms += 100;
    out.write(c); // Two such intervals cannot fit in a single 4 MiB block.
    require(fs::file_size(temp.file) > header, "Byte limit did not commit block early");
    out.close();
    Reader in;
    in.open(temp.file);
    const auto second = in.read(1);
    require(second.changes.size() == Column::max_changes && second.changes.back().before == 2 &&
            second.depth(100) == 1 && in.read(0).events.size() == 1,
            "Early checkpoint lost a depth change");
}

void damage() {
    Scratch temp;
    Writer out;
    out.open(temp.file, "US.TEST");
    for (int i = 0; i < 300; ++i) out.write(observed(i));
    const auto committed = fs::file_size(temp.file);
    out.write(observed(300));
    out.close();
    const auto full = fs::file_size(temp.file);
    require(committed > 44 && full > committed + 40, "30-second checkpoint not flushed");
    for (const auto length : {full-1, committed+5}) {
        fs::resize_file(temp.file, length);
        Reader in;
        in.open(temp.file);
        require(!in.warning().empty() && in.size() == 300 && in.read(299).depth(10000) == 800,
                "Truncated tail lost a complete block or gave no warning");
    }
    fs::resize_file(temp.file, committed);
    const auto corrupt = [&](std::streamoff pos) {
        std::fstream file(temp.file, std::ios::binary | std::ios::in | std::ios::out);
        file.seekg(pos);
        const auto byte = file.get();
        file.seekp(pos);
        file.put(static_cast<char>(byte ^ 8));
        require(bool(file), "Cannot modify test file");
    };
    const auto read = [&]{ Reader in; in.open(temp.file); (void)in.read(0); };
    corrupt(static_cast<std::streamoff>(committed-1));
    rejects(read, "Damaged compressed data accepted");
    corrupt(static_cast<std::streamoff>(committed-1));
    corrupt(44+24);
    rejects(read, "Damaged block length accepted");
    corrupt(44+24);
    corrupt(8);
    rejects(read, "Damaged symbol accepted");
}

void invalidInput() {
    Scratch temp;
    Writer out;
    rejects([&]{ out.open(temp.file, ".bad"); }, "Invalid symbol accepted");
    out.open(temp.file, "US.TEST");
    out.write(observed(0));
    rejects([&]{ out.write(observed(0)); }, "Duplicate interval accepted");
    auto c = observed(1);
    c.changes[0].before++;
    rejects([&]{ out.write(c); }, "Invalid prior quantity accepted");
    out.close();
    Reader in;
    in.open(temp.file);
    require(in.size() == 1 && in.read(0).depth(10000) == 501, "Invalid input damaged valid prefix");
}
} // namespace

int main() {
    try {
        roundTrip();
        gapAndSnapshots();
        silentIntervals();
        largeIntervals();
        damage();
        invalidInput();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
