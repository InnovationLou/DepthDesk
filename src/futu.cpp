#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>

#include "futu.hpp"
#include "../third_party/nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#ifdef BM_QUOTA_DIAGNOSTICS
#include <ostream>
#include <set>
#endif
#include <stdexcept>
#include <thread>
#include <unordered_set>

namespace bm {
namespace {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr int US = 11;
constexpr unsigned init = 1001, keepAlive = 1004, subscribe = 3001, subInfo = 3003, tickers = 3011,
                   snapshot = 3012, book = 3013, staticInfo = 3202;
constexpr int pollMs = 15;

struct Cancelled {};

struct Winsock {
    Winsock() {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data)) throw std::runtime_error("Windows 网络初始化失败");
    }
    ~Winsock() { WSACleanup(); }
};

// The official local OpenD protocol specifies a 44-byte little-endian FT
// header. On Windows the 32-bit fields are unaligned, so use memcpy.
// https://openapi.futunn.com/futu-api-doc/ftapi/protocol.html
using Digest = std::array<unsigned char, 20>;
Digest checksum(std::string_view text) {
    Digest hash{};
    auto* data = reinterpret_cast<unsigned char*>(const_cast<char*>(text.data()));
    if (BCryptHash(BCRYPT_SHA1_ALG_HANDLE, nullptr, 0, data, static_cast<ULONG>(text.size()),
                   hash.data(), static_cast<ULONG>(hash.size())) < 0)
        throw std::runtime_error("OpenD 数据校验失败");
    return hash;
}
std::uint32_t get32(const char* bytes) {
    std::uint32_t result;
    std::memcpy(&result, bytes, sizeof(result));
    return result;
}
std::string frame(unsigned id, unsigned serial, const Json& params) {
    const auto body = Json{{"c2s", params}}.dump();
    const auto digest = checksum(body);
    const auto n = static_cast<unsigned>(body.size());
    std::string header(44, '\0');
    header[0] = 'F'; header[1] = 'T'; header[6] = 1;
    std::memcpy(header.data() + 2, &id, 4);
    std::memcpy(header.data() + 8, &serial, 4);
    std::memcpy(header.data() + 12, &n, 4);
    std::memcpy(header.data() + 16, digest.data(), digest.size());
    return header + body;
}

std::int64_t receiptTicks() {
    FILETIME ft{};
    GetSystemTimePreciseAsFileTime(&ft);
    return (std::int64_t(ft.dwHighDateTime) << 32) + ft.dwLowDateTime;
}

struct Message {
    unsigned id, serial;
    Json data;
    std::int64_t received = 0; // Windows 100 ns ticks when recv supplied the last byte.
};

#ifdef BM_QUOTA_DIAGNOSTICS
struct Rejected : std::runtime_error {
    unsigned protocol;
    int retType, errCode;
    Rejected(unsigned id, const Json& reply, const std::string& message)
        : std::runtime_error(message), protocol(id), retType(reply.value("retType", -1)),
          errCode(reply.value("errCode", 0)) {}
};
#endif

class LocalConnection {
    Winsock winsock_;
    SOCKET fd_ = INVALID_SOCKET;
    WSAEVENT readEvent_ = WSA_INVALID_EVENT;
    bool closing_ = false;
    std::stop_token stop_;
    unsigned serial_ = 0;
    std::string pending_;
    std::int64_t pendingTime_ = 0;
    Clock::time_point heartbeat_, timeout_;
    std::chrono::seconds interval_{10};

    bool ready(bool write, int waitMs = pollMs) {
        if (stop_.stop_requested()) throw Cancelled{};
        if (!write && readEvent_ != WSA_INVALID_EVENT) {
            if (closing_) return true;
            const auto result = WSAWaitForMultipleEvents(1, &readEvent_, FALSE, waitMs, FALSE);
            if (stop_.stop_requested()) throw Cancelled{};
            if (result == WSA_WAIT_TIMEOUT) return false;
            WSANETWORKEVENTS events{};
            if (result != WSA_WAIT_EVENT_0 || WSAEnumNetworkEvents(fd_, readEvent_, &events))
                throw std::runtime_error("无法读取本机 OpenD 连接状态");
            // FD_CLOSE may accompany the last data. Drain it before reporting EOF.
            closing_ = (events.lNetworkEvents & FD_CLOSE) != 0;
            return closing_ || (events.lNetworkEvents & FD_READ);
        }
        fd_set active{}, error{};
        FD_SET(fd_, &active);
        FD_SET(fd_, &error);
        timeval wait{0, waitMs * 1000};
        const int result = select(0, write ? nullptr : &active, write ? &active : nullptr,
                                  &error, &wait);
        if (result < 0 || FD_ISSET(fd_, &error))
            throw std::runtime_error("无法连接本机 OpenD，请检查客户端及端口");
        return result != 0;
    }

    Message decode(unsigned id, unsigned serial, std::string_view body) const {
        // Never include raw OpenD messages, identifiers or JSON fragments in errors.
        auto json = Json::parse(body, [this](int depth, Json::parse_event_t e, Json& item) {
            if (stop_.stop_requested()) throw Cancelled{};
            if (depth > 32) throw std::runtime_error("OpenD 数据结构异常");
            if (e == Json::parse_event_t::key && depth == 1)
                return item != "loginUserID" && item != "connID" && item != "connAESKey" && item != "aesCBCiv";
            return true;
        });
        if (json.value("retType", -1) != 0) {
            const auto msg = json.value("retMsg", std::string{});
            const auto reason = "OpenD " + std::to_string(id) + " " +
                (msg.empty() ? "请求失败，请检查登录状态和行情权限" : msg);
#ifdef BM_QUOTA_DIAGNOSTICS
            throw Rejected(id, json, reason);
#else
            throw std::runtime_error(reason);
#endif
        }
        auto& s2c = json["s2c"];
        return {id, serial, std::move(s2c)};
    }

public:
    explicit LocalConnection(std::stop_token cancel) : stop_(cancel) {}
    ~LocalConnection() {
        if (fd_ != INVALID_SOCKET) closesocket(fd_);
        if (readEvent_ != WSA_INVALID_EVENT) WSACloseEvent(readEvent_);
    }
    LocalConnection(const LocalConnection&) = delete;
    LocalConnection& operator=(const LocalConnection&) = delete;

    unsigned sendRequest(unsigned id, const Json& params) {
        const auto bytes = frame(id, ++serial_, params);
        const auto limit = Clock::now() + 2s;
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            if (Clock::now() > limit) throw std::runtime_error("OpenD 发送超时");
            if (!ready(true)) continue;
            const int sent = send(fd_, bytes.data() + offset, static_cast<int>(bytes.size() - offset), 0);
            if (sent < 0 && WSAGetLastError() == WSAEWOULDBLOCK) continue;
            if (sent <= 0) throw std::runtime_error("OpenD 连接已断开");
            offset += sent;
        }
        return serial_;
    }

    // Register after connecting. Both a socket event and request_stop() can
    // wake the worker without polling the network between sampling deadlines.
    void watchReads() {
        readEvent_ = WSACreateEvent();
        if (readEvent_ == WSA_INVALID_EVENT || WSAEventSelect(fd_, readEvent_, FD_READ | FD_CLOSE))
            throw std::runtime_error("无法监听本机 OpenD 行情推送");
    }
    void interruptRead() const noexcept { WSASetEvent(readEvent_); }

    bool receive(Message& out, int waitMs = pollMs) {
        if (stop_.stop_requested()) throw Cancelled{};
        if (pending_.size() >= 44) {
            const auto* h = pending_.data();
            const auto id = get32(h + 2), serial = get32(h + 8), n = get32(h + 12);
            if (h[0] != 'F' || h[1] != 'T' || h[6] != 1 || h[7] != 0 || !n ||
                n > (id == staticInfo ? 64u : 8u) * 1024u * 1024u)
                throw std::runtime_error("本机服务未返回 OpenD JSON 行情数据，请核对端口和通信配置");
            if (pending_.size() >= 44 + n) {
                const std::string_view body(h + 44, n);
                const auto hash = checksum(body);
                if (std::memcmp(hash.data(), h + 16, hash.size()) != 0)
                    throw std::runtime_error("OpenD 数据包校验不通过");
                try {
                    out = decode(id, serial, body);
                    out.received = pendingTime_;
                } catch (...) {
                    // A diagnostic session can recheck quota after a rejected request.
                    pending_.erase(0, 44 + n);
                    throw;
                }
                pending_.erase(0, 44 + n);
                return true;
            }
        }
        if (!ready(false, waitMs)) return false;
        std::array<char, 65536> bytes;
        const int count = recv(fd_, bytes.data(), static_cast<int>(bytes.size()), 0);
        if (count < 0 && !closing_ && WSAGetLastError() == WSAEWOULDBLOCK) return false;
        if (count <= 0) throw std::runtime_error("本机 OpenD 连接已断开，请重新连接");
        // Packets completed in the same recv share a time. Keep wire order,
        // including the order within a tickerList, without inventing delays.
        out.received = pendingTime_ = receiptTicks();
        pending_.append(bytes.data(), count);
        return false;
    }

    Json request(unsigned id, const Json& data) {
        const auto serial = sendRequest(id, data);
        const auto deadline = Clock::now() + (id == staticInfo ? 30s : 6s);
        Message msg{};
        while (Clock::now() < deadline) {
            if (receive(msg) && msg.id == id && msg.serial == serial)
                return std::move(msg.data);
        }
        throw std::runtime_error("OpenD 请求超时，请检查客户端及端口");
    }

    void open(unsigned short port) {
        if (!port) throw std::runtime_error("端口不能为零");
        if (stop_.stop_requested()) throw Cancelled{};
        fd_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        u_long nonblocking = 1;
        if (fd_ == INVALID_SOCKET || ioctlsocket(fd_, FIONBIO, &nonblocking))
            throw std::runtime_error("无法创建 OpenD 连接");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        const int result = connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (result && WSAGetLastError() != WSAEWOULDBLOCK)
            throw std::runtime_error("本机 OpenD 未运行或端口错误");
        const auto deadline = Clock::now() + 3s;
        while (!ready(true)) {
            if (Clock::now() > deadline) throw std::runtime_error("连接本机 OpenD 超时");
        }
        const auto info = request(init, {{"clientVer", 100}, {"clientID",
            "DepthDesk-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetCurrentThreadId())},
            {"pushProtoFmt", 1}, {"recvNotify", false}});
        interval_ = std::chrono::seconds(std::clamp(info.at("keepAliveInterval").get<int>() / 2, 1, 15));
        heartbeat_ = Clock::now() + interval_;
        timeout_ = Clock::now() + 3 * interval_ + 5s;
    }

    void maintain(bool acknowledged) {
        const auto now = Clock::now();
        if (acknowledged) timeout_ = now + 3 * interval_ + 5s;
        if (now >= timeout_) throw std::runtime_error("OpenD 心跳超时，请重新连接");
        if (now >= heartbeat_) {
            sendRequest(keepAlive, {{"time", std::to_string(std::time(nullptr))}});
            heartbeat_ = now + interval_;
        }
    }

    void release(const Json& subscription) noexcept {
        // Restrict cleanup to this connection and this symbol. OpenD can defer
        // releasing a very recent subscription until its minimum lifetime.
        try {
            auto data = subscription;
            data["isSubOrUnSub"] = false;
            data["isRegOrUnRegPush"] = false;
            const auto bytes = frame(subscribe, ++serial_, data);
            send(fd_, bytes.data(), static_cast<int>(bytes.size()), 0);
            shutdown(fd_, SD_SEND);
        } catch (...) {}
    }
};

bool validCode(std::string_view code) {
    return !code.empty() && code.size() <= 32 &&
        code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") == std::string_view::npos;
}

// The US depth push does not always include server timestamps. Use the
// Windows Eastern time zone rules and a single receipt clock for both streams.
const DYNAMIC_TIME_ZONE_INFORMATION& easternZone() {
    static const auto east = [] {
        DYNAMIC_TIME_ZONE_INFORMATION zone{};
        for (DWORD i = 0; EnumDynamicTimeZoneInformation(i, &zone) == ERROR_SUCCESS; ++i)
            if (wcscmp(zone.TimeZoneKeyName, L"Eastern Standard Time") == 0) return zone;
        throw std::runtime_error("Windows 缺少美国东部时区数据");
    }();
    return east;
}

std::int64_t easternTime(std::int64_t windowsMs) {
    SYSTEMTIME utc{}, local{};
    const auto raw = windowsMs * 10000;
    FILETIME ft{static_cast<DWORD>(raw), static_cast<DWORD>(raw >> 32)};
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTimeEx(&easternZone(), &utc, &local) ||
        !SystemTimeToFileTime(&local, &ft))
        throw std::runtime_error("无法读取美国东部时间");
    const auto ticks = (static_cast<std::int64_t>(ft.dwHighDateTime) << 32) + ft.dwLowDateTime;
    return ticks / 10000 - 11644473600000LL;
}

// Cache the zone conversion for all packets received in a single 100 ms bucket.
class ReceiptClock {
    std::int64_t start_ = 0, eastern_ = 0;
    int offset_ = 0;
public:
    std::int64_t read(std::int64_t ticks = 0) {
        if (!ticks) ticks = receiptTicks();
        const auto ms = ticks / 10000;
        const auto start = ms - ms % Market::interval_ms;
        if (start_ != start) {
            start_ = start;
            eastern_ = easternTime(start);
            offset_ = 0;
        }
        offset_ = std::max(offset_, static_cast<int>((ticks - start * 10000) * 100));
        return eastern_;
    }
    int offsetNs() const { return offset_; }
    std::int64_t startTicks() const { return start_ * 10000; }
    int untilNext() const {
        return static_cast<int>(std::clamp<std::int64_t>(start_ + Market::interval_ms - receiptTicks() / 10000,
                                                         0, Market::interval_ms));
    }
};

// OpenD timestamps are Unix seconds. recvTime is a diagnostic on a different
// clock and must never be used as the execution time.
std::int64_t sourceMillis(const Json& row, const char* field) {
    const auto it = row.find(field);
    if (it == row.end() || !it->is_number()) return 0;
    const double seconds = it->get<double>();
    if (!(seconds >= 946684800. && seconds < 4102444800.)) return 0;
    return std::llround(seconds * 1000.);
}

std::int64_t tradeTime(const Json& row) {
    if (const auto ms = sourceMillis(row, "timestamp")) return ms;
    const auto it = row.find("time");
    if (it == row.end() || !it->is_string()) return 0;
    const std::string_view s = it->get_ref<const std::string&>();
    // US stock time strings are Eastern local, with optional .fff or :fff.
    if ((s.size() != 19 && s.size() != 23) || s[4] != '-' || s[7] != '-' || s[10] != ' ' ||
        s[13] != ':' || s[16] != ':' || (s.size() == 23 && s[19] != '.' && s[19] != ':')) return 0;
    SYSTEMTIME local{}, utc{};
    const auto field = [&](int pos, int len, WORD& out) {
        const auto* first = s.data() + pos;
        const auto [end, ec] = std::from_chars(first, first + len, out);
        return ec == std::errc{} && end == first + len;
    };
    if (!field(0,4,local.wYear) || local.wYear < 2000 || local.wYear >= 2100 ||
        !field(5,2,local.wMonth) || !field(8,2,local.wDay) || !field(11,2,local.wHour) ||
        !field(14,2,local.wMinute) || !field(17,2,local.wSecond) ||
        (s.size() == 23 && !field(20,3,local.wMilliseconds))) return 0;
    FILETIME ft{};
    if (!TzSpecificLocalTimeToSystemTimeEx(&easternZone(), &local, &utc) ||
        !SystemTimeToFileTime(&utc, &ft)) return 0;
    return ((std::int64_t(ft.dwHighDateTime) << 32) + ft.dwLowDateTime) / 10000 - 11644473600000LL;
}

std::int64_t integer(const Json& value) {
    if (value.is_number_integer()) return value.get<std::int64_t>();
    const auto& str = value.get_ref<const std::string&>();
    std::int64_t n{};
    auto [pos, ec] = std::from_chars(str.data(), str.data() + str.size(), n);
    if (ec != std::errc{} || pos != str.data() + str.size())
        throw std::runtime_error("OpenD 返回了无效的整数");
    return n;
}

int price(const Json& row) {
    const double n = row.at("price").get<double>();
    if (!(n > 0 && n < 10000000.)) return 0;
    return static_cast<int>(std::lround(n * 100));
}

int parseSide(const Json& data, bool buy, Column& col) {
    const auto side = data.find(buy ? "orderBookBidList" : "orderBookAskList");
    if (side == data.end()) return 0;
    std::map<int, float> levels;
    for (const auto& row : *side) {
        const int p = price(row);
        const auto n = integer(row.at("volume"));
        if (p > 0 && n > 0) levels[p] += static_cast<float>(n);
    }
    if (levels.empty()) return 0;
    const int best = buy ? levels.rbegin()->first : levels.begin()->first;
    (buy ? col.bid : col.ask) = best;
    auto& dense = buy ? col.bids : col.asks;
    auto& sparse = buy ? col.extra_bids : col.extra_asks;
    for (const auto& [p, quantity] : levels) {
        const int offset = std::abs(p - best);
        if (offset < Column::levels) dense[offset] = quantity;
        else sparse.emplace_back(p, quantity);
    }
    return static_cast<int>(levels.size());
}

// OpenD sends price-level snapshots, not order IDs. A disappearance may be
// caused by the depth limit. Report only the observed size change.
class PushBatch {
    int openingBid_ = 0, openingAsk_ = 0;
    std::vector<BookEvent> events_;
    std::vector<DepthChange> changes_;
    std::vector<Trade> trades_;

    void checkSpace() const {
        if (events_.size() >= Column::max_events)
            throw std::runtime_error("富途盘口与逐笔超过单帧事件容量，已停止接收");
    }

    static int quantity(const Column& c, int p, bool buy) {
        if (buy ? !c.bid || p > c.bid : !c.ask || p < c.ask) return 0;
        return static_cast<int>(c.depth(p));
    }
    static void eachLevel(const Column& c, const auto& add) {
        for (bool buy : {true, false}) {
            const int best = buy ? c.bid : c.ask;
            if (!best) continue;
            const auto& sizes = buy ? c.bids : c.asks;
            for (int j = 0; j < Column::levels; ++j)
                if (sizes[j]) add(best + (buy ? -j : j), static_cast<int>(sizes[j]), buy);
            for (const auto& [p, size] : (buy ? c.extra_bids : c.extra_asks))
                add(p, static_cast<int>(size), buy);
        }
    }

public:
    bool empty() const { return events_.empty(); }

    void update(const Column& before, const Column& after, const Json& data, int ns) {
        checkSpace();
        // A price can switch sides within one atomic push. Drop absent levels
        // first so reversing the changes can reconstruct the preceding book.
        const auto start = changes_.size();
        eachLevel(before, [&](int p, int size, bool buy) {
            if (!quantity(after, p, buy)) changes_.push_back({p, size, 0, buy});
        });
        eachLevel(after, [&](int p, int size, bool buy) {
            const int old = quantity(before, p, buy);
            if (old != size) changes_.push_back({p, old, size, buy});
        });
        if (changes_.size() > Column::max_changes) {
            changes_.resize(start);
            throw std::runtime_error("富途盘口超过单帧变动容量，已停止接收");
        }
        const auto bidMs = sourceMillis(data, "svrRecvTimeBidTimestamp");
        const auto askMs = sourceMillis(data, "svrRecvTimeAskTimestamp");
        // A dual-sided snapshot has no single source time if its sides differ.
        const auto sourceMs = !after.ask ? bidMs : !after.bid ? askMs : bidMs == askMs ? bidMs : 0;
        events_.push_back({ns, 0, after.bid, after.ask, -1, static_cast<int>(changes_.size()), 'L', sourceMs});
    }

    void print(const Column& state, int ns, std::uint64_t seq, std::int64_t tradedAt, Trade t) {
        checkSpace();
        if (trades_.size() >= Market::max_trades)
            throw std::runtime_error("富途逐笔超过单列容量，已停止接收");
        events_.push_back({ns, seq, state.bid, state.ask, static_cast<int>(trades_.size()),
                           static_cast<int>(changes_.size()), 'T', tradedAt});
        trades_.push_back(t);
    }

    Column preview(const Column& state, std::int64_t period, std::int64_t startTicks) const {
        auto copy = *this;
        auto out = copy.close(state, period);
        // Extend the newest book to the actual sampling instant. The clock
        // resolves 100 ns, leaving room to distinguish even the latest push
        // from a closed interval while the producer drains buffered packets.
        out.throughNs = static_cast<int>(std::clamp<std::int64_t>((receiptTicks() - startTicks) * 100,
            out.events.back().offsetNs + 1, Column::durationNs - 1));
        return out;
    }

    Column close(const Column& state, std::int64_t period) {
        Column out = state;
        out.eventSource = EventSource::Futu;
        out.timestamp_ms = period;
        out.openBid = openingBid_;
        out.openAsk = openingAsk_;
        out.trades.swap(trades_);
        out.changes.swap(changes_);
        out.events.swap(events_);
        openingBid_ = state.bid;
        openingAsk_ = state.ask;
        return out;
    }
};

bool sameStock(const Json& data, const std::string& code) {
    const auto& sec = data.at("security");
    return sec.at("market") == US && sec.at("code") == code;
}

struct SubscriptionInfo {
    FutuQuota quota;
    // A book sets bit 0 and a ticker sets bit 1. Shared data is counted once.
    std::map<std::string, unsigned> own, others;
};

SubscriptionInfo subscriptions(LocalConnection& socket) {
    auto data = socket.request(subInfo, {{"isReqAllConn", true}});
    SubscriptionInfo result;
    auto& q = result.quota;
    q.used = data.at("totalUsedQuota").get<int>();
    q.remaining = data.at("remainQuota").get<int>();
    std::map<std::string, unsigned> all;
    for (auto& conn : data["connSubInfoList"]) {
        const bool self = conn.at("isOwnConnData").get<bool>();
        (self ? q.own : q.others) += conn.at("usedQuota").get<int>();
        auto& codes = self ? result.own : result.others;
        for (auto& group : conn["subInfoList"]) {
            const auto type = group.at("subType").get<int>();
            if (type != 2 && type != 4) continue;
            for (const auto& sec : group["securityList"]) {
                if (sec.at("market") != US) continue;
                const auto& code = sec.at("code").get_ref<const std::string&>();
                codes[code] |= type == 2 ? 1u : 2u;
                all[code] |= codes[code];
            }
        }
    }
    for (const auto& [code, flags] : all) {
        q.usBooks += (flags & 1) != 0;
        q.usTickers += (flags & 2) != 0;
        q.usBoth += flags == 3;
    }
    for (const auto& [code, flags] : result.own) q.ownBoth += flags == 3;
    return result;
}

#ifdef BM_QUOTA_DIAGNOSTICS
// The manual diagnostics never print server messages, identifiers or codes.
bool reportRejection(std::ostream& out, const Rejected& error) {
    const std::string_view message(error.what());
    auto has = [&](std::string_view word) { return message.find(word) != message.npos; };
    const bool quota = has("额度") || has("額度") || has("配额") || has("配額") ||
                       has("quota") || has("Quota");
    const auto reason = quota ? "quota" : has("权限") || has("權限") || has("permission") ? "permission" :
        has("频率") || has("頻率") || has("频繁") || has("rate limit") ? "rate_limit" :
        has("上限") || has("最多") || has("limit") ? "limit" : "unspecified";
    out << "rejected protocol=" << error.protocol << " retType=" << error.retType
        << " errCode=" << error.errCode << " reason=" << reason << std::endl;
    return quota;
}

void describe(std::ostream& out, const char* phase, const FutuQuota& q) {
    out << phase << " used=" << q.used << " remaining=" << q.remaining
        << " own=" << q.own << " other_connections_sum=" << q.others
        << " us_both=" << q.usBoth << " own_both=" << q.ownBoth << std::endl;
}

std::vector<std::string> probeCodes(LocalConnection& socket, const SubscriptionInfo& base, int count) {
    const auto data = socket.request(staticInfo, {{"market", US}, {"secType", 3}});
    std::set<std::string> stocks;
    for (const auto& item : data.at("staticInfoList")) {
        const auto& basic = item.at("basic");
        const auto& sec = basic.at("security");
        if (basic.value("delisting", false) || basic.at("secType") != 3 || sec.at("market") != US) continue;
        const auto code = sec.at("code").get<std::string>();
        if (code.size() <= 4 && !code.empty() && code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") ==
            std::string::npos && !base.others.contains(code)) stocks.insert(code);
    }
    std::vector<std::string> codes;
    for (const auto& [code, mask] : base.others) {
        if (mask != 3 || !validCode(code)) return {};
        codes.push_back(code);
    }
    // Prefer liquid, listed stocks so the two snapshot checks are meaningful.
    for (const auto* code : {"AAPL","MSFT","NVDA","AMZN","GOOGL","META","TSLA","AMD","AVGO","INTC",
         "ORCL","CRM","NFLX","QCOM","MU","CSCO","ADBE","IBM","PLTR","ARM","TSM","ASML","SHOP","COIN",
         "UBER","DIS","BA","CAT","GE","WMT","HD","KO","PEP","COST","MCD","SBUX","NKE","UNH","PFE",
         "MRK","ABBV","LLY","JNJ","XOM","CVX","JPM","BAC","WFC","GS","V","MA","PYPL","AXP","C","MS"})
        if (stocks.erase(code)) codes.emplace_back(code);
    for (const auto& code : stocks) {
        if (static_cast<int>(codes.size()) >= count) break;
        codes.push_back(code);
    }
    if (static_cast<int>(codes.size()) < count) return {};
    codes.resize(count);
    return codes;
}

void changeSubscriptions(LocalConnection& socket, const std::vector<std::string>& codes,
                         int start, int end, bool add, unsigned mask = 3) {
    Json securities = Json::array(), types = Json::array();
    for (int i = start; i < end; ++i) securities.push_back({{"market", US}, {"code", codes.at(i)}});
    if (mask & 1) types.push_back(2);
    if (mask & 2) types.push_back(4);
    socket.request(subscribe, {{"securityList", securities}, {"subTypeList", types},
        {"isSubOrUnSub", add}, {"isRegOrUnRegPush", false}, {"isFirstPush", false}, {"session", 3}});
}

bool probeBook(LocalConnection& socket, const std::string& code, std::ostream& out) {
    const Json security{{"market", US}, {"code", code}};
    const auto data = socket.request(snapshot, {{"security", security}, {"num", 10}});
    Column column;
    const int bids = parseSide(data, true, column), asks = parseSide(data, false, column);
    const bool ok = sameStock(data, code) && (bids || asks);
    out << "book_valid=" << ok << " bids=" << bids << " asks=" << asks << std::endl;
    return ok;
}
#endif

} // namespace

FutuQuota fetchFutuQuota(unsigned short port) {
    try {
        LocalConnection socket({});
        socket.open(port);
        return subscriptions(socket).quota;
    } catch (const std::exception&) {
        throw std::runtime_error("无法获取本机 OpenD 订阅额度，请检查端口和连接状态");
    }
}

#ifdef BM_QUOTA_DIAGNOSTICS
bool diagnostics::probeFutuQuota(unsigned short port, int batch, int chunk, bool extra,
                                 int expectedExisting, std::ostream& out) {
    if (batch < 1 || batch > 600 || chunk < 0 || chunk > batch) return false;
    if (!chunk) chunk = batch;
    LocalConnection socket({});
    socket.open(port);
    const auto base = subscriptions(socket);
    const auto& q = base.quota;
    describe(out, "before", q);
    const int capacity = std::min(600, q.usBoth + q.remaining / 2);
    if (q.own || !base.own.empty() || q.usBooks != q.usBoth || q.usTickers != q.usBoth ||
        q.used != q.usBoth * 2 || q.remaining < 0 || q.usBoth > batch || batch > capacity ||
        (extra && capacity != batch) || (expectedExisting >= 0 && q.usBoth != expectedExisting)) {
        out << "aborted: unexpected baseline or capacity" << std::endl;
        return false;
    }
    const auto unchanged = [&](const SubscriptionInfo& now) {
        return now.others == base.others && now.quota.others == q.others && now.quota.total() == q.total();
    };
    const auto codes = probeCodes(socket, base, batch + int(extra));
    const auto check = subscriptions(socket);
    if (codes.empty() || !unchanged(check) || check.quota.used != q.used || check.quota.own) {
        out << "aborted: baseline changed or insufficient eligible stocks" << std::endl;
        return false;
    }
    int attempted = 0;
    bool ok = false;
    auto releaseAt = Clock::now();
    try {
        while (attempted < batch) {
            const int start = attempted;
            attempted = std::min(batch, attempted + chunk);
            changeSubscriptions(socket, codes, start, attempted, true);
            out << "batch accepted count=" << attempted - start << std::endl;
        }
        const auto current = subscriptions(socket);
        describe(out, "batch", current.quota);
        ok = unchanged(current) && current.quota.ownBoth == batch && current.quota.usBoth == batch;
        for (int i = 0; i < batch && ok; ++i) ok = current.own.contains(codes[i]) && current.own.at(codes[i]) == 3;
        bool limitVerified = !extra;
        if (ok && extra) {
            ++attempted;
            out << "extra ";
            bool quotaRejected = false;
            try {
                changeSubscriptions(socket, codes, batch, attempted, true);
                out << "accepted" << std::endl;
            } catch (const Rejected& error) {
                quotaRejected = reportRejection(out, error) && error.protocol == subscribe;
            }
            const auto after = subscriptions(socket);
            describe(out, "after_extra", after.quota);
            ok = unchanged(after) && after.quota.ownBoth >= batch;
            limitVerified = ok && quotaRejected && current.own == after.own &&
                current.quota.used == after.quota.used && current.quota.own == after.quota.own &&
                current.quota.remaining == after.quota.remaining;
            out << "quota_limit_verified=" << limitVerified << std::endl;
        }
        releaseAt = Clock::now() + 62s;
        if (ok) {
            out << "first ";
            const bool first = probeBook(socket, codes.front(), out);
            out << "last ";
            const bool last = probeBook(socket, codes[batch - 1], out);
            ok = first && last && limitVerified;
        } else out << "incomplete batch or changed external usage" << std::endl;
    } catch (const Rejected& error) {
        reportRejection(out, error);
        ok = false;
        releaseAt = Clock::now() + 62s;
    } catch (...) {
        out << "batch request failed; checking for partial subscriptions" << std::endl;
        ok = false;
        releaseAt = Clock::now() + 62s;
    }

    try {
        const auto active = subscriptions(socket);
        describe(out, "before_cleanup", active.quota);
        if (active.quota.own || !active.own.empty()) {
            // Wait past OpenD's one-minute minimum, including any partial
            // successes. Only remove the exact pairs present on our socket.
            out << "waiting for 62s minimum hold before local cleanup" << std::endl;
            socket.maintain(true);
            while (Clock::now() < releaseAt) {
                Message packet{};
                socket.maintain(socket.receive(packet) && packet.id == keepAlive);
            }
            for (unsigned mask : {3u, 2u, 1u}) {
                std::vector<std::string> release;
                for (int i = 0; i < attempted; ++i) {
                    const auto found = active.own.find(codes[i]);
                    if (found != active.own.end() && found->second == mask) release.push_back(codes[i]);
                }
                const auto n = static_cast<int>(release.size());
                for (int i = 0; i < n; i += chunk)
                    changeSubscriptions(socket, release, i, std::min(n, i + chunk), false, mask);
            }
        }
        const auto final = subscriptions(socket);
        describe(out, "final", final.quota);
        const bool cleaned = final.own.empty() && final.quota.own == 0;
        const bool restored = unchanged(final) && final.quota.used == q.used;
        out << "own_cleared=" << cleaned << " external_unchanged=" << restored << std::endl;
        return ok && cleaned && restored;
    } catch (const Rejected& error) {
        reportRejection(out, error);
    } catch (...) {}
    out << "cleanup unverified; closing only the diagnostic connection" << std::endl;
    return false;
}
#endif

std::vector<FutuSymbol> fetchFutuSymbols(unsigned short port, std::stop_token cancel) {
    try {
        LocalConnection socket(cancel);
        socket.open(port);
        std::vector<FutuSymbol> result;
        std::unordered_set<std::string> seen;
        for (int type : {3, 4}) {
            const auto data = socket.request(staticInfo, {{"market", US}, {"secType", type}});
            for (const auto& item : data.at("staticInfoList")) {
                if (cancel.stop_requested()) return {};
                const auto& basic = item.at("basic");
                const auto& sec = basic.at("security");
                if (basic.value("delisting", false) || sec.at("market") != US ||
                    basic.at("secType") != type) continue;
                const auto code = sec.at("code").get<std::string>();
                if (validCode(code) && seen.insert(code).second)
                    result.push_back({"US." + code, basic.at("name").get<std::string>(), type == 4});
            }
        }
        if (result.empty()) throw std::runtime_error("OpenD 未返回美股列表");
        return result;
    } catch (const Cancelled&) {
        return {};
    } catch (const Json::exception&) {
        throw std::runtime_error("OpenD 美股列表格式不受支持");
    }
}

struct FutuFeed::Impl {
    mutable std::mutex guard;
    FutuStatus current;
    std::deque<Column> queue;
    // The producer appends in place. Only a UI request makes a copy of the
    // current prefix, bounded by the screen refresh rate, not the push rate.
    Column lastBook;
    PushBatch batch;
    std::int64_t pendingPeriod = -1, startTicks = 0;
    std::jthread worker;

    void report(const FutuStatus& status) {
        std::lock_guard lock(guard);
        current = status;
    }
    void publish(std::int64_t period, const FutuStatus* updated) {
        std::lock_guard lock(guard);
        if (queue.size() >= 600)
            throw std::runtime_error("行情队列积压超过 60 秒，已停止接收，请重新连接");
        pendingPeriod = -1;
        auto col = batch.close(lastBook, period);
        Market::validate(col);
        queue.push_back(std::move(col));
        if (updated) current = *updated;
    }

    void stream(std::stop_token cancel, std::string symbol, unsigned short port, FutuStatus& status) {
        for (auto& ch : symbol) if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        if (!symbol.starts_with("US.") || !validCode(symbol.substr(3)))
            throw std::runtime_error("请输入美股代码，例如 US.NVDA");
        const auto code = symbol.substr(3);
        const Json security{{"market", US}, {"code", code}};
        // No cached first ticker push. Session ALL includes US extended trading.
        const Json sub{{"securityList", Json::array({security})}, {"subTypeList", {2, 4}},
                       {"isSubOrUnSub", true}, {"isRegOrUnRegPush", true},
                       {"isFirstPush", false}, {"session", 3}};
        LocalConnection socket(cancel);
        socket.open(port);
        const unsigned subSeq = socket.sendRequest(subscribe, sub);
        struct Release {
            LocalConnection& connection;
            const Json& subscription;
            ~Release() { connection.release(subscription); }
        } release{socket, sub};
        socket.watchReads();
        std::stop_callback interrupt(cancel, [&socket] { socket.interruptRead(); });
        status.state = FutuState::Waiting;
        status.message = "富途正在订阅盘口与逐笔";
        report(status);

        std::deque<std::int64_t> recent;
        std::unordered_set<std::int64_t> seen;
        bool subscribed = false;
        unsigned snapshotSeq = 0;
        std::uint64_t pushes = 0;
        ReceiptClock receipt;
        auto period = receipt.read();
        const auto deadline = Clock::now() + 10s;
        auto lastPush = Clock::now();
        bool statusChanged = false;
        int shownBids = -1, shownAsks = -1;
        const auto refresh = [&] {
            if (!subscribed) return false;
            if (!status.books) {
                if (!statusChanged) return false;
                status.state = FutuState::Waiting;
                status.message = status.prints ? "富途已收到逐笔，等待首个有效盘口" :
                                                "富途已订阅，等待首个有效盘口";
            } else if ((pushes < 2 && !status.prints) || Clock::now() - lastPush > 15s) {
                if (status.state == FutuState::Waiting && !statusChanged) return false;
                status.state = FutuState::Waiting;
                status.message = "富途盘口快照，等待新推送";
            } else {
                if (status.state == FutuState::Live && !statusChanged) return false;
                if (status.state != FutuState::Live || shownBids != status.bidLevels ||
                    shownAsks != status.askLevels) {
                    shownBids = status.bidLevels;
                    shownAsks = status.askLevels;
                    status.message = "富途推送 · 买 " + std::to_string(shownBids) +
                        " 档 · 卖 " + std::to_string(shownAsks) + " 档";
                }
                status.state = FutuState::Live;
            }
            statusChanged = false;
            return true;
        };
        auto flush = [&] {
            const bool changed = refresh();
            if (!subscribed || (batch.empty() && !lastBook.has_bid() && !lastBook.has_ask())) {
                if (changed) report(status);
                return;
            }
            publish(period, changed ? &status : nullptr);
        };
        try {
            while (!cancel.stop_requested()) {
                Message packet{};
                const bool ready = socket.receive(packet, receipt.untilNext());
                socket.maintain(ready && packet.id == keepAlive);
                if (!subscribed && Clock::now() >= deadline)
                    throw std::runtime_error("OpenD 行情订阅超时");
                const auto now = receipt.read(packet.received);
                if (now < period) throw std::runtime_error("美东时间回拨，请重新连接行情");
                if (period < now) {
                    flush();
                    period = now;
                }
                if (!ready) continue;
                const auto& data = packet.data;
                if (packet.id == subscribe && packet.serial == subSeq) {
                    subscribed = true;
                    snapshotSeq = socket.sendRequest(snapshot, {{"security", security}, {"num", 60}});
                    statusChanged = true;
                    if (refresh()) report(status);
                } else if (!subscribed) {
                    continue;
                } else if (packet.id == book || (packet.id == snapshot && packet.serial == snapshotSeq)) {
                    if (!sameStock(data, code) || data.value("orderBookType", 0) != 0) continue;
                    // An in-flight pull cannot replace a fresher pushed book.
                    if (packet.id == snapshot && pushes) continue;
                    Column next;
                    const auto nb = parseSide(data, true, next);
                    const auto na = parseSide(data, false, next);
                    if ((!nb && !na) || (nb && na && next.bid >= next.ask)) continue;
                    Market::validate(next);
                    {
                        std::lock_guard lock(guard);
                        batch.update(lastBook, next, data, receipt.offsetNs());
                        lastBook = std::move(next);
                        pendingPeriod = period;
                        startTicks = receipt.startTicks();
                    }
                    ++status.books;
                    statusChanged = true;
                    status.bidLevels = nb;
                    status.askLevels = na;
                    if (packet.id == book) { ++pushes; lastPush = Clock::now(); }
                } else if (packet.id == tickers) {
                    if (!sameStock(data, code) || !data.contains("tickerList")) continue;
                    for (const auto& t : data.at("tickerList")) {
                        // Never stamp cached startup prints or disconnect backfill
                        // with the current reception time.
                        const auto source = t.value("pushDataType", 0);
                        if (source == 3 || source == 2) continue;
                        const int p = price(t);
                        const auto size = integer(t.at("volume"));
                        if (!p || size <= 0) continue;
                        if (size > INT_MAX)
                            throw std::runtime_error("富途逐笔超过单列容量，已停止接收");
                        const auto seq = t.contains("sequence") ? integer(t.at("sequence")) : 0;
                        if (seq) {
                            if (!seen.insert(seq).second) continue;
                            recent.push_back(seq);
                            if (recent.size() > 65536) { seen.erase(recent.front()); recent.pop_front(); }
                        }
                        const auto dir = t.value("dir", 0);
                        const bool neutral = dir != 1 && dir != 2;
                        const auto tradedAt = tradeTime(t);
                        {
                            std::lock_guard lock(guard);
                            batch.print(lastBook, receipt.offsetNs(), static_cast<std::uint64_t>(seq),
                                        tradedAt, {p, static_cast<int>(size), dir == 1, neutral});
                            pendingPeriod = period;
                            startTicks = receipt.startTicks();
                        }
                        ++status.prints;
                        statusChanged = true;
                        if (neutral) ++status.neutral;
                        lastPush = Clock::now();
                    }
                }
            }
        } catch (...) {
            if (!batch.empty()) flush();
            throw;
        }
        if (!batch.empty()) flush();
    }
};

FutuFeed::FutuFeed() : impl_(std::make_unique<Impl>()) {}
FutuFeed::~FutuFeed() { stop(); }

void FutuFeed::start(std::string symbol, unsigned short port) {
    stop();
    FutuStatus status{FutuState::Connecting, "正在连接本机富途 OpenD"};
    {
        std::lock_guard lock(impl_->guard);
        impl_->queue.clear();
        impl_->lastBook = {};
        impl_->batch = {};
        impl_->pendingPeriod = -1;
        impl_->current = status;
    }
    impl_->worker = std::jthread([ptr = impl_.get(), status, symbol = std::move(symbol), port]
                                 (std::stop_token token) mutable {
        try {
            ptr->stream(token, symbol, port, status);
            return;
        } catch (const Cancelled&) {
            return;
        } catch (const Json::exception&) {
            status.message = "富途返回的行情格式无法解析";
        } catch (const std::exception& e) {
            status.message = e.what();
        }
        status.state = FutuState::Error;
        ptr->report(status);
    });
}
void FutuFeed::stop() {
    if (!impl_->worker.joinable()) return;
    impl_->worker.request_stop();
    impl_->worker.join();
    std::lock_guard lock(impl_->guard);
    impl_->current.state = FutuState::Idle;
    impl_->current.message.clear();
}
bool FutuFeed::pop(Column& out, bool includePreview) {
    std::lock_guard lock(impl_->guard);
    if (impl_->queue.empty()) {
        if (!includePreview || impl_->pendingPeriod < 0) return false;
        out = impl_->batch.preview(impl_->lastBook, impl_->pendingPeriod, impl_->startTicks);
        impl_->pendingPeriod = -1;
        return true;
    }
    out = std::move(impl_->queue.front());
    impl_->queue.pop_front();
    return true;
}
FutuStatus FutuFeed::status() const {
    std::lock_guard lock(impl_->guard);
    return impl_->current;
}

} // namespace bm
