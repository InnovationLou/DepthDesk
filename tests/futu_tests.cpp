#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include "futu.hpp"
#include "replay.hpp"

#include <array>
#include <chrono>
#include <cstring>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using namespace std::chrono_literals;
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Socket {
    SOCKET fd = INVALID_SOCKET;
    ~Socket() { if (fd != INVALID_SOCKET) closesocket(fd); }
};

void readAll(SOCKET fd, char* bytes, int size) {
    while (size > 0) {
        int n = recv(fd, bytes, size, 0);
        check(n > 0, "missing client request");
        bytes += n;
        size -= n;
    }
}

std::array<unsigned char, 20> digest(std::string& s) {
    std::array<unsigned char, 20> out{};
    check(BCryptHash(BCRYPT_SHA1_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(s.data()),
          static_cast<ULONG>(s.size()), out.data(), 20) >= 0, "checksum");
    return out;
}

std::string request(SOCKET fd, unsigned id, unsigned serial) {
    std::array<char, 44> bytes;
    readAll(fd, bytes.data(), 44);
    unsigned n = 0;
    std::memcpy(&n, bytes.data() + 12, 4);
    check(bytes[0] == 'F' && bytes[1] == 'T' && bytes[6] == 1 && n < 2048 &&
          !std::memcmp(bytes.data() + 2, &id, 4) && !std::memcmp(bytes.data() + 8, &serial, 4),
          "unexpected protocol or serial");
    std::string s(n, ' ');
    readAll(fd, s.data(), static_cast<int>(n));
    check(!std::memcmp(bytes.data() + 16, digest(s).data(), 20), "wrong body checksum");
    return s;
}

std::string packet(unsigned id, unsigned serial, std::string body) {
    std::string out(44, '\0');
    out[0] = 'F'; out[1] = 'T'; out[6] = 1;
    const auto n = static_cast<unsigned>(body.size());
    std::memcpy(out.data() + 2, &id, 4);
    std::memcpy(out.data() + 8, &serial, 4);
    std::memcpy(out.data() + 12, &n, 4);
    std::memcpy(out.data() + 16, digest(body).data(), 20);
    return out + body;
}

void sendAll(SOCKET fd, std::string_view message) {
    while (!message.empty()) {
        const auto n = send(fd, message.data(), static_cast<int>(message.size()), 0);
        check(n > 0, "failed local write");
        message.remove_prefix(n);
    }
}

void test() {
    // The mock binds only to an ephemeral loopback port. CTest neither opens
    // the user's OpenD service nor consumes a market-data subscription.
    Socket listener{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof(address);
    check(!bind(listener.fd, reinterpret_cast<sockaddr*>(&address), len) &&
          !getsockname(listener.fd, reinterpret_cast<sockaddr*>(&address), &len) &&
          !listen(listener.fd, 3), "mock service");
    const auto port = ntohs(address.sin_port);
    const auto acceptClient = [&] {
        fd_set read{};
        FD_SET(listener.fd, &read);
        timeval timeout{3, 0};
        check(select(0, &read, nullptr, nullptr, &timeout) > 0, "client failed to start");
        const auto fd = accept(listener.fd, nullptr, nullptr);
        DWORD milliseconds = 3000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&milliseconds), 4);
        request(fd, 1001, 1);
        return fd;
    };
    const auto connectFeed = [&](bm::FutuFeed& feed) {
        feed.start("US.NVDA", port);
        return acceptClient();
    };
    const auto subscribe = [](SOCKET fd) {
        sendAll(fd, packet(1001, 1, R"({"retType":0,"s2c":{"keepAliveInterval":2}})"));
        request(fd, 3001, 2);
        sendAll(fd, packet(3001, 2, R"({"retType":0})"));
        request(fd, 3012, 3);
    };
    const auto waitError = [](bm::FutuFeed& feed) {
        for (int n = 0; n < 200 && feed.status().state != bm::FutuState::Error; ++n)
            std::this_thread::sleep_for(5ms);
        check(feed.status().state == bm::FutuState::Error, "missing error status");
    };
    bm::FutuFeed feed;
    {
        // Shared subscriptions count once globally. Querying must not subscribe.
        auto work = std::async(std::launch::async, [port] { return bm::fetchFutuQuota(port); });
        Socket peer{acceptClient()};
        sendAll(peer.fd, packet(1001, 1, R"({"retType":0,"s2c":{"keepAliveInterval":30}})"));
        const auto query = request(peer.fd, 3003, 2);
        check(query.find("\"isReqAllConn\":true") != std::string::npos, "quota query scope");
        sendAll(peer.fd, packet(3003, 2, R"({"retType":0,"s2c":{
          "totalUsedQuota":4,"remainQuota":96,"connSubInfoList":[
            {"usedQuota":0,"isOwnConnData":true},
            {"usedQuota":2,"isOwnConnData":false,"subInfoList":[
              {"subType":2,"securityList":[{"market":11,"code":"A"}]},
              {"subType":4,"securityList":[{"market":11,"code":"A"}]}]},
            {"usedQuota":3,"isOwnConnData":false,"subInfoList":[
              {"subType":2,"securityList":[{"market":11,"code":"A"},{"market":11,"code":"B"}]},
              {"subType":4,"securityList":[{"market":1,"code":"B"}]}]}]}})"));
        const auto quota = work.get();
        check(quota.total() == 100 && quota.used == 4 && quota.remaining == 96 &&
              quota.own == 0 && quota.others == 5 && quota.usBooks == 2 && quota.usTickers == 1 &&
              quota.usBoth == 1 && quota.ownBoth == 0, "quota totals or shared symbols");
        char byte{};
        check(recv(peer.fd, &byte, 1, 0) == 0, "quota request sent an unexpected follow-up");
    }
    {
        Socket peer{connectFeed(feed)};
        const auto first = packet(1001, 1, R"({"retType":0,"s2c":{"keepAliveInterval":30}})");
        sendAll(peer.fd, first.substr(0, 13));
        std::this_thread::sleep_for(10ms);
        sendAll(peer.fd, first.substr(13));
        const auto sub = request(peer.fd, 3001, 2);
        check(sub.find("\"subTypeList\":[2,4]") != std::string::npos &&
              sub.find("\"session\":3") != std::string::npos &&
              sub.find("\"isFirstPush\":false") != std::string::npos, "invalid subscription");
        sendAll(peer.fd, packet(3001, 2, R"({"retType":0})"));
        request(peer.fd, 3012, 3);
        check(feed.status().state == bm::FutuState::Waiting, "live before first book");
        const std::string base = R"({"retType":0,"s2c":{"security":{"market":11,"code":"NVDA"},)";
        sendAll(peer.fd, packet(3013, 0, base + R"("orderBookBidList":[{"price":99,"volume":200},
          {"price":94,"volume":"400"},{"price":99,"volume":"50"}],
          "orderBookAskList":[{"price":99.01,"volume":"6"}]}})") +
          packet(3012, 3, base + R"("orderBookAskList":[{"price":200,"volume":"44"}]}})") +
          packet(3011, 0, base + R"("tickerList":[
          {"dir":1,"sequence":"9007199254740992","volume":"23","price":99.01,"pushDataType":1,"timestamp":1781271065.806},
          {"dir":1,"sequence":"9007199254740992","volume":"23","price":99.01,"pushDataType":1},
          {"dir":2,"sequence":"9007199254740993","volume":14,"price":99,"pushDataType":1,"time":"2026-01-12 09:31:05:806"},
          {"dir":3,"sequence":"9","volume":"5","price":99,"time":"2026-06-12 09:31:05.806"},
          {"dir":0,"sequence":"10","volume":"7","price":99,"recvTime":1781271065.806},
          {"dir":1,"sequence":"11","volume":"51","price":99,"pushDataType":3},
          {"dir":2,"sequence":"12","volume":"52","price":99,"pushDataType":2}]}})"));
        std::this_thread::sleep_for(350ms);
        check(feed.status().state == bm::FutuState::Live, "no live status after fresh push");
        feed.stop();
        auto release = request(peer.fd, 3001, 4);
        check(release.find("\"isSubOrUnSub\":false") != std::string::npos, "missing release");
        bm::Column c;
        int buys = 0, sells = 0, neutral = 0, n = 0, prints = 0, books = 0;
        std::int64_t previous = 0;
        while (feed.pop(c)) {
            check(c.timestamp_ms > previous && c.timestamp_ms % 100 == 0, "time order");
            previous = c.timestamp_ms;
            check(c.bid == 9900 && c.ask == 9901 && c.depth(9900) == 250 &&
                  c.depth(9901) == 6 && c.depth(9400) == 400, "visible or sparse price wrong");
            check(c.eventSource == bm::EventSource::Futu, "missing or incorrect event source");
            check(c.openBid == (n ? 9900 : 0) && c.openAsk == (n ? 9901 : 0), "lost opening book");
            int batchNs = -1;
            for (const auto& e : c.events) {
                if (e.kind == 'L') {
                    check(++books == 1 && e.tradeIndex < 0 && e.changeEnd == 3 && !e.sourceMs,
                          "stale snapshot replaced pushed book");
                } else {
                    constexpr std::int64_t times[] = {1781271065806LL,1768228265806LL,1781271065806LL,0};
                    constexpr std::uint64_t sequences[] = {9007199254740992ULL,9007199254740993ULL,9,10};
                    check(e.kind == 'T' && prints < 4 && e.sequence == sequences[prints] && e.sourceMs == times[prints],
                          "ticker timestamp, sequence or delivery order changed");
                    if (batchNs < 0) batchNs = e.offsetNs;
                    check(e.tradeIndex == prints && e.offsetNs == batchNs, "batch receipt time fabricated");
                    ++prints;
                }
            }
            for (auto& t : c.trades) (t.neutral ? neutral : t.buy ? buys : sells) += t.size;
            ++n;
        }
        check(n >= 2 && buys == 23 && sells == 14 && neutral == 12 && prints == 4 && books == 1,
              "bad direction, deduplication or stale print");
    }
    {
        // A push can land just before a wall-clock boundary. Retry with a
        // fresh push if that interval closed before this thread got to poll.
        Socket peer{connectFeed(feed)};
        subscribe(peer.fd);
        const auto payload = packet(3011, 0, R"({"retType":0,"s2c":{"security":{"market":11,"code":"NVDA"},
          "tickerList":[{"dir":1,"volume":"9","price":100}]}})");
        bm::Column c;
        std::int64_t previewStamp = -1;
        int closed = 0, sent = 0;
        while (previewStamp < 0 && sent < 8) {
            sendAll(peer.fd, payload);
            ++sent;
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (!feed.pop(c, true)) {
                check(std::chrono::steady_clock::now() < deadline, "No live preview or closing interval");
                std::this_thread::sleep_for(1ms);
            }
            check(c.events.size() == 1 && c.trades.size() == 1, "Incomplete live push");
            if (c.throughNs < bm::Column::durationNs) {
                previewStamp = c.timestamp_ms;
                check(c.throughNs > c.events.back().offsetNs, "Live prefix has the wrong clock position");
            } else ++closed;
        }
        check(previewStamp >= 0, "Live previews stalled until the next checkpoint");
        feed.stop();
        while (feed.pop(c)) {
            check(c.timestamp_ms == previewStamp && c.throughNs == bm::Column::durationNs &&
                  c.events.size() == 1 && c.trades.front().size == 9, "Preview consumed or altered the close");
            ++closed;
        }
        check(closed == sent && !feed.pop(c, true), "Stopping lost a prefix or left a stale preview");
    }
    {
        // Several complete snapshots, a side flip, and a trade all arrive in
        // wire order. Every prefix must reconstruct the observed depth.
        Socket peer{connectFeed(feed)};
        subscribe(peer.fd);
        const std::string base = R"({"retType":0,"s2c":{"security":{"market":11,"code":"NVDA"},)";
        const auto a = packet(3013, 0, base + R"("orderBookBidList":[{"price":99.90,"volume":200},{"price":96,"volume":55}],
            "orderBookAskList":[{"price":100,"volume":40},{"price":102,"volume":70}],
            "svrRecvTimeBidTimestamp":1781271065.806,"svrRecvTimeAskTimestamp":1781271065.806}})");
        const auto ticker = packet(3011, 0, base + R"("tickerList":[{"dir":1,"sequence":"55","volume":"9","price":100}]}})");
        const auto b = packet(3013, 0, base + R"("orderBookBidList":[{"price":100,"volume":111}],
            "orderBookAskList":[{"price":100.20,"volume":80},{"price":102,"volume":70}],
            "svrRecvTimeBidTimestamp":1781271065.806,"svrRecvTimeAskTimestamp":1781271065.809}})");
        const auto d = packet(3013, 0, base + R"("orderBookBidList":[{"price":100,"volume":5}],
            "orderBookAskList":[{"price":100.20,"volume":80},{"price":102,"volume":70}]}})");
        sendAll(peer.fd, a + ticker + b + d + d);
        check(!shutdown(peer.fd, SD_SEND), "push train EOF");
        waitError(feed);
        int index = 0, bid = 0, ask = 0;
        bm::Column c;
        namespace fs = std::filesystem;
        const auto root = fs::temp_directory_path() / ("DepthDesk-futu-" +
            std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
        check(fs::create_directory(root), "temporary recording directory");
        struct Cleanup {
            fs::path root;
            ~Cleanup() {
                std::error_code ec;
                fs::remove(root / "feed.ddr", ec);
                fs::remove(root, ec);
            }
        } cleanup{root};
        bm::Recorder recorder;
        recorder.startNew(root / "feed.ddr", "US.NVDA");
        std::vector<bm::BookEvent> observed;
        while (feed.pop(c)) {
            check(c.eventSource == bm::EventSource::Futu && c.openBid == bid && c.openAsk == ask,
                  "snapshot discontinuity");
            for (std::size_t j = 0; j < c.events.size(); ++j) {
                const auto& e = c.events[j];
                check(index < 5 && e.kind == "LTLLL"[index], "snapshot merged, lost, or reordered");
                const auto part = c.prefix(j+1, e.offsetNs + 1);
                bm::Market::validate(part);
                bid = index < 2 ? 9990 : 10000;
                ask = index < 2 ? 10000 : 10020;
                const int size = index < 2 ? 40 : index == 2 ? 111 : 5;
                check(e.bid == bid && e.ask == ask && part.depth(10000)==size &&
                      part.depth(9600)==(index < 2 ? 55 : 0) && part.depth(10200)==70 &&
                      c.depthAt(10000, j+1)==size, "intraframe book reconstruction");
                check(e.sourceMs == (index ? 0 : 1781271065806LL), "fabricated vendor time");
                if (index == 1) check(e.sequence == 55 && part.trades.front().size == 9, "lost ticker");
                if (index == 4) check(c.changeEnd(j) == e.changeEnd, "duplicate snapshot invented changes");
                ++index;
            }
            observed.insert(observed.end(), c.events.begin(), c.events.end());
            recorder.write(c);
        }
        check(index == 5, "final book-only pushes discarded");
        recorder.stop();
        bm::Replay replay;
        replay.open(root / "feed.ddr");
        check(replay.hasEvents() && replay.warning().empty(), "rejected recorded OpenD data");
        std::size_t i = 0;
        while (replay.read_next(c)) {
            check(c.eventSource == bm::EventSource::Futu, "wrong replay source");
            for (const auto& e : c.events) {
                const auto& pushed = observed.at(i++);
                check(e.kind == pushed.kind && e.sequence == pushed.sequence &&
                      e.sourceMs == pushed.sourceMs && e.offsetNs == pushed.offsetNs &&
                      e.bid == pushed.bid && e.ask == pushed.ask && e.changeEnd == pushed.changeEnd &&
                      e.tradeIndex == pushed.tradeIndex, "OpenD event changed during recording");
            }
        }
        check(i == observed.size(), "recording lost OpenD events");
    }
    {
        // A trade can precede the first valid book. Do not defer it to a
        // later frame or invent a request time or sequence.
        Socket peer{connectFeed(feed)};
        subscribe(peer.fd);
        sendAll(peer.fd, packet(3011, 0, R"({"retType":0,"s2c":{"security":{"market":11,"code":"NVDA"},
            "tickerList":[{"volume":7,"price":99.5,"time":"invalid"}]}})"));
        check(!shutdown(peer.fd, SD_SEND), "trade-only EOF");
        waitError(feed);
        bm::Column column;
        check(feed.pop(column) && column.events.size() == 1 && column.events[0].kind == 'T' &&
              !column.events[0].sourceMs && !column.events[0].sequence && !column.bid && !column.ask &&
              column.trades.size() == 1 && column.trades[0].neutral, "trade-only period lost or falsified");
    }
    {
        // A silent market still needs heartbeat, sampling and prompt cancellation.
        Socket peer{connectFeed(feed)};
        subscribe(peer.fd);
        sendAll(peer.fd, packet(3012, 3, R"({"retType":0,"s2c":{"security":{"market":11,"code":"NVDA"},
              "orderBookBidList":[{"price":99,"volume":200}]}})"));
        const auto ping = request(peer.fd, 1004, 4);
        check(ping.find("\"time\"") != std::string::npos, "idle heartbeat missing");
        sendAll(peer.fd, packet(1004, 4, R"({"retType":0})"));
        const auto status = feed.status();
        check(status.state == bm::FutuState::Waiting && status.books == 1 && status.prints == 0,
              "snapshot or heartbeat incorrectly counted as live market data");
        bm::Column column;
        int samples = 0;
        while (feed.pop(column)) {
            check(column.bid == 9900 && !column.has_ask() && column.trades.empty() &&
                  column.timestamp_ms % bm::Market::interval_ms == 0, "invalid idle sample");
            check(column.detailed() && column.events.size() == (samples ? 0 : 1),
                  "idle interval invented a new book");
            ++samples;
        }
        check(samples >= 6, "sampling stalled in quiet market");
        std::this_thread::sleep_for(10ms);
        const auto start = std::chrono::steady_clock::now();
        feed.stop();
        check(std::chrono::steady_clock::now() - start < 100ms, "stop did not interrupt idle wait");
        request(peer.fd, 3001, 5);
    }
    {
        Socket peer{connectFeed(feed)};
        subscribe(peer.fd);
        check(!shutdown(peer.fd, SD_SEND), "failed to signal EOF");
        waitError(feed);
        check(!feed.status().message.empty(), "missing disconnect reason while awaiting snapshot");
    }
    {
        // An FD_CLOSE notification may arrive alongside the final data.
        Socket peer{connectFeed(feed)};
        subscribe(peer.fd);
        sendAll(peer.fd, packet(3012, 3, R"({"retType":0,"s2c":{"security":{"market":11,"code":"NVDA"},
              "orderBookAskList":[{"price":99,"volume":300}]}})") +
            packet(3011, 0, R"({"retType":0,"s2c":{"security":{"market":11,"code":"NVDA"},
              "tickerList":[{"dir":1,"sequence":"20","volume":12,"price":99}]}})"));
        check(!shutdown(peer.fd, SD_SEND), "failed to signal final EOF");
        waitError(feed);
        bm::Column column;
        int shares = 0;
        while (feed.pop(column))
            for (const auto& trade : column.trades) shares += trade.size;
        check(shares == 12, "last print lost on disconnect");
    }
    {
        Socket peer{connectFeed(feed)};
        sendAll(peer.fd, packet(1001, 1, R"({"retType":-1,"retMsg":"not authorized"})"));
        waitError(feed);
        check(feed.status().message.find("not authorized") != std::string::npos, "permission error");
    }
    {
        Socket peer{connectFeed(feed)};
        auto invalid = packet(1001, 1, R"({"retType":0})");
        invalid.back() ^= 1;
        sendAll(peer.fd, invalid);
        waitError(feed);
    }
    {
        Socket peer{connectFeed(feed)};
        const auto start = std::chrono::steady_clock::now();
        feed.stop();
        check(std::chrono::steady_clock::now() - start < 300ms, "stop blocked on pending input");
    }
    std::stop_source stop;
    stop.request_stop();
    check(bm::fetchFutuSymbols(port, stop.get_token()).empty(), "cancelled symbol lookup");
}
} // namespace

int main() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 1;
    try {
        test();
        std::cout << "Offline OpenD events, recording, replay, quota, framing, heartbeat and disconnect passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        WSACleanup();
        return 1;
    }
    WSACleanup();
}
