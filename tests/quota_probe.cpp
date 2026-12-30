#include "futu.hpp"

#include <algorithm>
#include <charconv>
#include <iostream>
#include <string_view>

namespace {
bool number(std::string_view text, int& n) {
    const auto end = text.data() + text.size();
    const auto r = std::from_chars(text.data(), end, n);
    return r.ec == std::errc{} && r.ptr == end && n >= 0;
}

void printQuota(const bm::FutuQuota& q) {
    std::cout << "total=" << q.total() << " used=" << q.used << " remaining=" << q.remaining
              << " own=" << q.own << " other_connections_sum=" << q.others
              << " us_books=" << q.usBooks << " us_tickers=" << q.usTickers
              << " us_both=" << q.usBoth << " own_both=" << q.ownBoth
              << " new_us_lv2_pairs_estimate=" << std::max(0, std::min(600 - q.usBooks, q.remaining / 2))
              << std::endl;
}
}

int main(int argc, char** argv) {
    int port = 11111, batch = 0, chunk = 0, existing = -1;
    bool extra = false, valid = true;
    for (int i = 1; i < argc && valid; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--extra") extra = true;
        else if (++i == argc) valid = false;
        else if (arg == "--port") valid = number(argv[i], port) && port && port <= 65535;
        else if (arg == "--batch") valid = number(argv[i], batch) && batch && batch <= 600;
        else if (arg == "--chunk") valid = number(argv[i], chunk) && chunk;
        else if (arg == "--expect-existing") valid = number(argv[i], existing);
        else valid = false;
    }
    if (!valid || chunk > batch || existing > batch || (!batch && (extra || existing >= 0))) {
        std::cerr << "Usage: quota_probe [--port 11111] [--batch N [--chunk K] [--extra] [--expect-existing M]]\n"
                  << "Default: query only. --batch: subscribe, hold for at least 62s, release and verify.\n";
        return 2;
    }
    try {
        const auto p = static_cast<unsigned short>(port);
        if (batch) return bm::diagnostics::probeFutuQuota(p, batch, chunk, extra, existing, std::cout) ? 0 : 1;
        printQuota(bm::fetchFutuQuota(p));
        return 0;
    } catch (...) {
        std::cerr << "OpenD local request failed. Check the port, quota and connection.\n";
        return 1;
    }
}
