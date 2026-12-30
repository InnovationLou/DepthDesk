#pragma once

#include "market.hpp"

#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>

namespace bm::event_io {

// DDEVT001: little-endian, no native padding. Read one packet at a time
// both while checking the CSV index and when seeking through that index.
using Seq = std::int64_t;
using Path = std::filesystem::path;
inline constexpr std::size_t fileBytes = 17, frameBytes = 24, eventBytes = 37, changeBytes = 13;
inline constexpr std::string_view magic = "DDEVT001";
inline constexpr std::string_view longMagic = "DDEVT002"; // Same records, 32-byte symbol field.
inline constexpr std::size_t longFileBytes = 8 + 32 + 1;
static_assert(sizeof(int) == 4);

[[noreturn]] inline void fail(const char* reason) { throw std::runtime_error(reason); }

inline Path companion(Path path) { return path.replace_extension(".events"); }

template<class T> inline T load(const char*& p) {
    T value;
    std::memcpy(&value, p, sizeof(value));
    if constexpr (std::endian::native == std::endian::big) {
        auto* raw = reinterpret_cast<char*>(&value);
        std::reverse(raw, raw + sizeof(value));
    }
    p += sizeof(value);
    return value;
}

template<class T> inline void store(char*& p, T value) {
    std::memcpy(p, &value, sizeof(value));
    if constexpr (std::endian::native == std::endian::big) std::reverse(p, p + sizeof(value));
    p += sizeof(value);
}

inline std::size_t bytes(std::size_t events, std::size_t changes) {
    return frameBytes + eventBytes * events + changeBytes * changes;
}

// Maintain the actual ladder, including sparse distant levels. On the first
// frame or after a gap the closing CSV is known, so walk the deltas backwards.
// Otherwise apply deltas to the preceding close. Check BBO only after a whole
// event: replaces and provider snapshots can modify multiple prices at once.
class BookCheck {
    using Side = std::map<int,int>;
    Side bids_, asks_;
    Seq previous_ = -1;

    static void levelCheck(Side& levels, const Column& c, bool buy, bool reset) {
        if (reset) levels.clear();
        auto it = levels.begin();
        auto visit = [&](int price, float size) {
            if (!size) return;
            if (reset) {
                levels.emplace_hint(levels.end(), price, static_cast<int>(size));
            } else {
                if (it == levels.end() || it->first != price || it->second != static_cast<int>(size))
                    fail("事件盘口与主文件挂单不符");
                ++it;
            }
        };
        if (buy) {
            for (auto [p,q] : c.extra_bids) visit(p,q);
            for (int i = Column::levels - 1; i >= 0; --i) visit(c.bid - i, c.bids[i]);
        } else {
            for (int i = 0; i < Column::levels; ++i) visit(c.ask + i, c.asks[i]);
            for (auto [p,q] : c.extra_asks) visit(p,q);
        }
        if (!reset && it != levels.end()) fail("事件盘口多出挂单价位");
    }

    void apply(const DepthChange& change, bool reverse) {
        auto& side = change.buy ? bids_ : asks_;
        const int from = reverse ? change.after : change.before;
        const int to = reverse ? change.before : change.after;
        auto it = side.lower_bound(change.price);
        const bool present = it != side.end() && it->first == change.price;
        if ((present ? it->second : 0) != from) fail("同价位挂单变化不连续");
        if (!to) {
            if (present) side.erase(it);
        } else if (present) it->second = to;
        else side.emplace_hint(it, change.price, to);
    }
    void touch(int bid, int ask) const {
        if ((bids_.empty() ? 0 : bids_.rbegin()->first) != bid ||
            (asks_.empty() ? 0 : asks_.begin()->first) != ask)
            fail("逐事件买卖一与挂单不符");
    }

public:
    void validate(const Column& c) {
        const bool reset = previous_ < 0 || c.timestamp_ms != previous_ + Market::interval_ms;
        if (reset) {
            levelCheck(bids_, c, true, true);
            levelCheck(asks_, c, false, true);
            int j = static_cast<int>(c.changes.size());
            while (j) apply(c.changes[--j], true);
        }
        touch(c.openBid, c.openAsk);
        int j = 0;
        for (const auto& e : c.events) {
            while (j < e.changeEnd) apply(c.changes[j++], false);
            touch(e.bid, e.ask);
        }
        levelCheck(bids_, c, true, false);
        levelCheck(asks_, c, false, false);
        previous_ = c.timestamp_ms;
    }
};

struct Position {
    Seq offset = 0;
    std::size_t fingerprint = 0;
};

class Reader {
    std::ifstream input_;
    EventSource source_ = EventSource::None;
    std::string symbol_, warning_;
    std::vector<char> packet_;
    std::vector<Position> positions_; // Ordinary CSVs need no extra index storage.
    Seq offset_ = 0;
    std::uint64_t sequence_ = 0;
    bool ledgerMatch_ = true;
    BookCheck book_;

    void reject(const std::exception& ex) {
        source_ = EventSource::None;
        if (input_.is_open()) input_.close();
        warning_ = "已忽略逐事件文件（" + std::string(ex.what()) + "）";
        book_ = {};
        std::vector<Position>().swap(positions_);
    }

    void validateSource(const Column& c) {
        for (std::size_t i = 0; i < c.events.size(); ++i) {
            const auto& e = c.events[i];
            const int start = c.changeEnd(i);
            const int updates = e.changeEnd - start;
            const bool print = e.tradeIndex >= 0;
            if (source_ == EventSource::Futu) {
                // Snapshot pushes and the ticker channel have no shared
                // exchange sequence. Preserve the actual receive order.
                if (e.kind != (print ? 'T' : 'L') || e.sourceMs < 0 || (print && updates))
                    fail("推送类型或时间无效");
                continue;
            }
            if (e.sequence <= sequence_) fail("消息序号未递增");
            sequence_ = e.sequence;
            const bool independent = e.kind == 'P' || e.kind == 'Q';
            if (std::string_view("AFDUXECPQ").find(e.kind) == std::string_view::npos ||
                e.sourceMs || (e.kind != 'C' && (independent || e.kind == 'E') != print) ||
                (independent && updates) || updates > (e.kind == 'U' ? 2 : 1))
                fail("ITCH 类型与成交不符");
            if (!print) continue;
            const auto& trade = c.trades[e.tradeIndex];
            if (trade.neutral != independent) fail("成交方向与消息类型不符");
            if (updates) {
                const auto& change = c.changes[start];
                if (change.before - change.after != trade.size || change.buy == trade.buy ||
                    (e.kind == 'E' && change.price != trade.price)) fail("成交信息与挂单变化不符");
            }
            if (c.prints.empty()) continue;
            const auto& t = c.prints[e.tradeIndex];
            const auto quoteMatches = [](Seq raw, int price) {
                // Subcent resting levels cannot be represented on the grid.
                return raw % 100 != 0 || raw / 100 == price;
            };
            if (e.sequence != t.sequence || e.kind != t.type || e.offsetNs != t.offsetNs ||
                !quoteMatches(t.bid, c.bidAt(i)) || !quoteMatches(t.ask, c.askAt(i)))
                ledgerMatch_ = false;
        }
    }

    Position decode(Column& c) {
        packet_.resize(frameBytes);
        if (!input_.read(packet_.data(), frameBytes)) fail("帧头截断或缺少帧");
        const char* p = packet_.data();
        if (load<Seq>(p) != c.timestamp_ms) fail("帧时间与主文件不符");
        c.eventSource = source_;
        c.openBid = load<int>(p);
        c.openAsk = load<int>(p);
        const auto n = load<int>(p), k = load<int>(p);
        if (n < 0 || n > Column::max_events || k < 0 || k > Column::max_changes)
            fail("事件或挂单数量超限");
        packet_.resize(bytes(n,k));
        if (packet_.size() != frameBytes && !input_.read(packet_.data()+frameBytes,
                static_cast<std::streamsize>(packet_.size()-frameBytes))) fail("事件数据截断");
        p = packet_.data()+frameBytes;
        c.events.resize(n);
        c.changes.resize(k);
        for (auto& e : c.events) {
            e.offsetNs = load<int>(p);
            e.sequence = load<std::uint64_t>(p);
            e.bid = load<int>(p);
            e.ask = load<int>(p);
            e.tradeIndex = load<int>(p);
            e.changeEnd = load<int>(p);
            e.kind = load<char>(p);
            e.sourceMs = load<Seq>(p);
        }
        for (auto& d : c.changes) {
            d.price = load<int>(p);
            d.before = load<int>(p);
            d.after = load<int>(p);
            const auto side = load<unsigned char>(p);
            if (side > 1) fail("档位方向错误");
            d.buy = side != 0;
        }
        // A cheap mutation check on random reads, not an integrity signature.
        const Position pos{offset_, std::hash<std::string_view>{}({packet_.data(), packet_.size()})};
        offset_ += static_cast<Seq>(packet_.size());
        return pos;
    }

public:
    bool active() const { return source_ != EventSource::None; }
    EventSource source() const { return source_; }
    void open(const Path& file) {
        try {
            const auto path = companion(file);
            if (!std::filesystem::exists(path)) return;
            input_.open(path, std::ios::binary);
            std::array<char,longFileBytes> header{};
            if (!input_.read(header.data(),8)) fail("文件头不符");
            const std::string_view version(header.data(),8);
            if (version != magic && version != longMagic) fail("文件头不符");
            const auto bytes = version == magic ? fileBytes : longFileBytes;
            if (!input_.read(header.data()+8, bytes-8)) fail("文件头不完整");
            symbol_.assign(header.data()+8,bytes-9);
            while (!symbol_.empty() && symbol_.back() == 0) symbol_.pop_back();
            if (header[bytes-1] != 1 && header[bytes-1] != 2) fail("数据源无效");
            source_ = static_cast<EventSource>(header[bytes-1]);
            offset_ = bytes;
        } catch (const std::exception& e) { reject(e); }
    }

    void consume(Column& c, std::string_view symbol, std::size_t index) {
        if (!active()) return;
        try {
            if (symbol != symbol_) fail("证券代码不符");
            const auto pos = decode(c);
            Market::validate(c);
            validateSource(c);
            book_.validate(c);
            positions_.resize(index + 1);
            positions_[index] = pos;
        } catch (const std::exception& e) { reject(e); }
    }

    void finish(std::string& warning, bool validLedger) {
        if (active()) {
            try {
                if (input_.peek() != std::char_traits<char>::eof() || input_.bad()) fail("包含额外的帧或读取失败");
                if (validLedger && !ledgerMatch_) fail("成交前盘口或成交信息与核对表不一致");
                book_ = {};
            } catch (const std::exception& e) { reject(e); }
        }
        if (!warning_.empty()) {
            if (!warning.empty()) warning += "。";
            warning += warning_;
        }
    }
    void attach(Column& c, std::size_t index) {
        if (!active()) return;
        const auto position = positions_.at(index);
        if (offset_ != position.offset || !input_.good()) {
            input_.clear();
            input_.seekg(position.offset);
            if (!input_) fail("逐事件文件跳转失败");
            offset_ = position.offset;
        }
        if (decode(c).fingerprint != position.fingerprint) fail("逐事件文件已变化，请重新打开");
    }
};

class Writer {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> output_{nullptr, std::fclose};
    std::vector<char> packet_;
    EventSource source_ = EventSource::None;
    void send(const char* p, std::size_t n) {
        if (std::fwrite(p,1,n,output_.get()) != n) fail("逐事件文件写入失败");
    }
public:
    void open(const Path& file, std::string_view symbol, EventSource source) {
        if (source == EventSource::None) return;
        if (symbol.size() > 32) fail("证券代码过长");
        const auto path = companion(file);
        // The sidecar must never clobber an unrelated file, even if another
        // writer created it in between the CSV check and the first frame.
#ifdef _WIN32
        std::FILE* f = nullptr;
        if (_wfopen_s(&f,path.c_str(),L"wbx") != 0) fail("无法新建逐事件文件，请更换录制文件名");
        output_.reset(f);
#else
        output_.reset(std::fopen(path.c_str(),"wbx"));
        if (!output_) fail("无法新建逐事件文件，请更换录制文件名");
#endif
        source_ = source;
        std::array<char,longFileBytes> header{};
        const auto version = symbol.size() <= 8 ? magic : longMagic;
        const auto bytes = version == magic ? fileBytes : longFileBytes;
        std::copy(version.begin(), version.end(), header.begin());
        std::copy(symbol.begin(),symbol.end(),header.begin()+8);
        header[bytes-1] = static_cast<char>(source);
        send(header.data(),bytes);
    }
    void write(const Column& c) {
        if (!output_) return;
        if (c.eventSource != source_) fail("录制过程中逐事件来源变化");
        packet_.resize(bytes(c.events.size(), c.changes.size()));
        auto* p = packet_.data();
        store(p,c.timestamp_ms);
        store(p,c.openBid);
        store(p,c.openAsk);
        store(p,static_cast<int>(c.events.size()));
        store(p,static_cast<int>(c.changes.size()));
        for (const auto& e : c.events) {
            store(p,e.offsetNs);
            store(p,e.sequence);
            store(p,e.bid);
            store(p,e.ask);
            store(p,e.tradeIndex);
            store(p,e.changeEnd);
            store(p,e.kind);
            store(p,e.sourceMs);
        }
        for (const auto& d : c.changes) {
            store(p,d.price);
            store(p,d.before);
            store(p,d.after);
            store(p,static_cast<char>(d.buy));
        }
        send(packet_.data(),packet_.size());
    }
    void flush() {
        if (output_ && std::fflush(output_.get()) != 0) fail("逐事件文件刷新失败");
    }
    void close() {
        if (output_ && std::fclose(output_.release()) != 0) fail("逐事件文件关闭或写入失败");
    }
};
} // namespace bm::event_io
