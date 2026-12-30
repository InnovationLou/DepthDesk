// Opt-in integration probe. Only contacts a local read-only quote service.
// Run from an empty working directory to keep test settings and recordings separate.
#include "tabs.hpp"
#include "replay.hpp"
#include "folders.hpp"

#include <iostream>
#include <thread>

using namespace bm;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

int wmain(int argc, wchar_t** argv) try {
    const bool restore = argc == 2 && std::wstring_view(argv[1]) == L"--restore";
    const bool hold = argc == 2 && std::wstring_view(argv[1]) == L"--hold";
    check(argc == 1 || restore || hold, "Usage: live_tabs_probe [--restore | --hold]");
    const auto dir = fs::current_path();
    check(restore || fs::is_empty(dir), "Use an empty working directory for the initial run");
    const auto sub = dir / "subscriptions.txt", cfg = dir / "folders.txt";
    Tabs tabs(sub);
    if (!restore) {
        saveFolders({dir / L"本地实录", dir / L"外部回放"},cfg);
        tabs.restore();
        check(!tabs.count() && !tabs.active().hasData(), "No saved symbols should show a blank session");
        tabs.connect(L"US.NVDA",11111);
        tabs.connect(L"AAPL",11111);
    } else {
        check(fs::exists(cfg) && fs::exists(sub), "No profile");
        tabs.restore();
    }
    const auto folders = loadFolders(cfg);
    check(folders.recording == dir / L"本地实录" && folders.replay == dir / L"外部回放", "Bad paths");
    check(tabs.count() == 2 && tabs.active().symbol == L"AAPL" && tabs.at(0).symbol == L"NVDA",
          "Unexpected tab order or selection");
    auto wait = [&](auto ready) {
        const auto until = std::chrono::steady_clock::now() + (hold ? 90s : 20s);
        do {
            tabs.tick(20);
            check(tabs.takeError().empty(),"Tab error");
            for(int i = 0; i < tabs.count(); ++i)
                if(tabs.at(i).error || tabs.at(i).saveFailed) {
                    std::wcerr << tabs.at(i).symbol << L" " << tabs.at(i).notice << std::endl;
                    throw std::runtime_error("Live or disk failure");
                }
            if (ready()) return;
            std::this_thread::sleep_for(20ms);
        } while (std::chrono::steady_clock::now() < until);
        throw std::runtime_error("Waiting for quotes timed out");
    };
    wait([&]{return tabs.at(0).market.last() >= 5 && tabs.at(1).market.last() >= 5;});
    std::cout << (restore ? "Restored" : "Created") << " USD tabs NVDA, AAPL, active=AAPL, two feeds ticking\n";
    const fs::path recordings[]{folders.recording / "NVDA.csv", folders.recording / "AAPL.csv"};
    if (!restore) {
        for (int i = 0; i < 2; ++i) {
            tabs.switchTo(i);
            tabs.record(recordings[i]);
        }
        const auto a = tabs.at(0).market.last(), b = tabs.at(1).market.last();
        tabs.switchTo(0);
        tabs.active().playPause();
        wait([&]{return tabs.at(1).market.last() >= b + 30;});
        tabs.switchTo(1);
        // When requested, keep the test subscriptions beyond OpenD's 60s minimum.
        wait([&]{return tabs.at(0).market.last() >= a + (hold ? 650 : 60);});
        check(tabs.at(0).recording && tabs.at(1).recording && tabs.at(0).paused, "Background recording lost");
    }
    tabs.shutdown();
    wait([&]{return !tabs.anySaving();});
    for (int i = 0; i < 2; ++i) {
        Replay r;
        r.open(recordings[i]);
        check(r.symbol() == (i ? "US.AAPL" : "US.NVDA") && r.size() >= (hold ? 640 : 50), "Bad recording");
        std::cout << r.symbol() << " " << r.size() << " frames\n";
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
