#include "futu.hpp"
#include "replay.hpp"

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>

// Manual only. Never run a real subscription as part of CTest.
int main(int argc, char** argv) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--symbols") {
            auto symbols = bm::fetchFutuSymbols();
            const auto funds = std::count_if(symbols.begin(), symbols.end(), [](const auto& s) {
                return s.etf;
            });
            std::cout << "symbols=" << symbols.size() << " funds=" << funds << '\n';
            return 0;
        }
        if (argc > 5) throw std::runtime_error("Usage: futu_probe [US.NVDA [11111 [seconds [output.ddr]]]]");
        const std::string symbol = argc > 1 ? argv[1] : "US.NVDA";
        const auto port = argc > 2 ? std::stoi(argv[2]) : 11111;
        const auto duration = argc > 3 ? std::stoi(argv[3]) : 10;
        if (port < 1 || port > 65535 || duration < 1 || duration > 300)
            throw std::runtime_error("Invalid port or duration");
        if (argc == 5) {
            const std::filesystem::path output(argv[4]);
            if (_wcsicmp(output.extension().c_str(), L".ddr") != 0)
                throw std::runtime_error("Expected an output path ending in .ddr");
            if (std::filesystem::exists(output)) throw std::runtime_error("Recording already exists");
        }
        bm::Recorder recorder;
        bm::Market market;
        bm::FutuFeed feed;
        feed.start(symbol, static_cast<unsigned short>(port));
        const auto deadline = Clock::now() + std::chrono::seconds(duration);
        bm::FutuStatus status;
        std::size_t buys = 0, sells = 0, neutral = 0;
        int maxBids = 0, maxAsks = 0;
        auto drain = [&] {
            bm::Column c;
            while (feed.pop(c)) {
                market.append(c);
                if (argc == 5) {
                    if (!recorder.active()) recorder.startNew(argv[4], symbol);
                    recorder.write(c);
                }
                for (const auto& t : c.trades) ++(t.neutral ? neutral : t.buy ? buys : sells);
            }
        };
        do {
            std::this_thread::sleep_for(20ms);
            drain();
            status = feed.status();
            maxBids = std::max(maxBids, status.bidLevels);
            maxAsks = std::max(maxAsks, status.askLevels);
            if (status.state == bm::FutuState::Error) throw std::runtime_error(status.message);
        } while (Clock::now() < deadline);
        feed.stop();
        drain();
        if (recorder.active()) recorder.stop();
        std::cout << symbol << " books=" << status.books << " depth=" << maxBids << '/'
                  << maxAsks << " samples=" << market.last() + 1 << " buys=" << buys
                  << " sells=" << sells << " neutral=" << neutral << " " << status.message << '\n';
        if (market.last() < 0) throw std::runtime_error("No valid book received");
        std::cout << "ET wall milliseconds " << market.timestamp_ms(0) << " ... "
                  << market.timestamp_ms(market.last()) << '\n';
        if (argc == 5) {
            bm::Replay replay;
            replay.open(argv[4]);
            if (!replay.hasEvents()) throw std::runtime_error("Missing push events: " + replay.warning());
            if (replay.size() != market.last() + 1) throw std::runtime_error("Recorded length mismatch");
            bm::Market restored;
            replay.seek(restored, replay.size() - 1);
            int books = 0, prints = 0, multiple = 0, changes = 0, sourceTimes = 0;
            for (auto i = restored.first(); i <= restored.last(); ++i) {
                const auto& f = restored.at(i);
                int received = 0;
                for (const auto& e : f.events) {
                    if (e.kind == 'L') { ++books; ++received; }
                    if (e.kind == 'T') { ++prints; sourceTimes += e.sourceMs != 0; }
                }
                multiple += received > 1;
                changes += static_cast<int>(f.changes.size());
                if (f.events.size() != market.at(i).events.size() || f.changes.size() != market.at(i).changes.size())
                    throw std::runtime_error("Recorded event mismatch");
            }
            std::cout << "push_books=" << books << " push_prints=" << prints
                      << " print_times=" << sourceTimes << " depth_changes=" << changes
                      << " multi_book_intervals=" << multiple << '\n';
            const auto& a = market.at(market.last());
            const auto& b = restored.at(restored.last());
            if (a.timestamp_ms != b.timestamp_ms || a.bid != b.bid || a.ask != b.ask ||
                a.bids != b.bids || a.asks != b.asks || a.extra_bids != b.extra_bids ||
                a.extra_asks != b.extra_asks)
                throw std::runtime_error("Recorded depth mismatch");
            std::cout << "Recorded and verified " << replay.size() << " samples\n";
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
