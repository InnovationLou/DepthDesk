#include "recording.hpp"

#include <zstd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <map>
#include <string_view>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace bm::recording {
namespace {
using Seq = std::int64_t;
using U16 = std::uint16_t;
using U32 = std::uint32_t;
using Bytes = std::vector<char>;
using View = std::string_view;

struct FileClose {
    void operator()(std::FILE* file) const noexcept { std::fclose(file); }
};
using FilePtr = std::unique_ptr<std::FILE, FileClose>;
static_assert(sizeof(int) == 4);

[[noreturn]] void fail(const char* reason) { throw std::runtime_error(reason); }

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

// Little endian, no native padding. File header: magic, zero-padded symbol,
// CRC32. Each independent block has a 40-byte header and one Zstd frame.
// The header CRC protects lengths and timestamps before we use them to seek.
constexpr View magic = "DDREC001";
constexpr View blockMagic = "BLK1";
constexpr int fileHeader = 44, blockHeader = 40;
constexpr Seq maxTime = 253402300800000LL;
constexpr Seq maxFrames = 4'000'000;
constexpr U32 framesPerBlock = 30'000 / Market::interval_ms;
constexpr U32 maxBytes = 4 * 1024 * 1024;
constexpr int maxPrice = 1'000'000'000, maxDepth = 16'777'216;
constexpr int sideLimit = Column::levels + Column::max_extra;
const std::string empty;
static_assert(sizeof(double) == 8 && Market::interval_ms == 100);
static_assert(U32(EventSource::None) == 0 && U32(EventSource::Futu) == 2);

U32 checksum(View bytes) {
    static constexpr auto table = [] {
        std::array<U32,256> result{};
        for (U32 i = 0; i < 256; ++i) {
            U32 value = i;
            for (int j = 0; j < 8; ++j)
                value = (value >> 1) ^ ((value & 1) ? 0xedb88320u : 0u);
            result[i] = value;
        }
        return result;
    }();
    U32 value = ~0u;
    for (unsigned char b : bytes) value = table[(value ^ b) & 255] ^ (value >> 8);
    return ~value;
}

void checkSymbol(View symbol) {
    constexpr View letters = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    if (symbol.empty() || symbol.size() > 32 || letters.find(symbol.front()) == View::npos)
        fail("录制证券代码无效");
    for (char ch : symbol)
        if (letters.find(ch) == View::npos && ch != '.' && ch != '-' && ch != '_')
            fail("录制证券代码无效");
}

template<class T> void put(Bytes& out, T value) {
    const auto start = out.size();
    out.resize(start + sizeof(T));
    auto* p = out.data() + start;
    store(p, value);
}

template<class T> T get(View& in) {
    if (in.size() < sizeof(T)) fail("录制数据块不完整");
    const auto* p = in.data();
    in.remove_prefix(sizeof(T));
    return load<T>(p);
}

View checkedHeader(View data, View marker) {
    if (!data.starts_with(marker)) fail("无法识别的录制文件或数据块版本");
    auto tail = data.substr(data.size() - sizeof(U32));
    data.remove_suffix(sizeof(U32));
    if (checksum(data) != get<U32>(tail)) fail("录制文件头或数据块头校验失败");
    data.remove_prefix(marker.size());
    return data;
}

void writeBytes(std::FILE* file, const Bytes& bytes) {
    if (std::fwrite(bytes.data(), 1, bytes.size(), file) != bytes.size())
        fail("写入录制文件失败，请检查磁盘空间");
}

void writeHeader(std::FILE* file, Bytes& header) {
    put(header, checksum({header.data(),header.size()}));
    writeBytes(file, header);
}

void syncBlock(std::FILE* file) {
    if (std::fflush(file)) fail("录制文件刷新失败");
#ifdef _WIN32
    if (_commit(_fileno(file))) fail("录制文件同步到磁盘失败");
#else
    if (::fsync(::fileno(file))) fail("录制文件同步到磁盘失败");
#endif
}

// A checkpoint lists only occupied prices. Positive prices are bids,
// negative prices are asks, and zero terminates the list.
void putBook(Bytes& out, const Column& c) {
    const auto level = [&](int price, float size) {
        if (!size) return;
        if (!price || price < -maxPrice || price > maxPrice) fail("录制盘口价格越界");
        put(out, price);
        put(out, static_cast<int>(size));
    };
    for (const auto& [price,size] : c.extra_bids) level(price, size);
    for (int i = Column::levels - 1; i >= 0; --i) {
        if (c.bids[i] && c.bid <= i) fail("录制买盘价格越界");
        level(c.bid - i, c.bids[i]);
    }
    for (int i = 0; i < Column::levels; ++i) level(-c.ask - i, c.asks[i]);
    for (const auto& [price,size] : c.extra_asks) level(-price, size);
    put(out, 0);
}

void putTrade(Bytes& out, const Trade& t) {
    put(out, t.price);
    put(out, t.size);
    put(out, static_cast<unsigned char>(int(t.buy) | (int(t.neutral) << 1)));
}

void putFrame(Bytes& out, const Column& c) {
    put(out, c.gap_center);
    if (!c.detailed()) {
        putBook(out, c);
        put(out, static_cast<int>(c.trades.size()));
        for (const auto& t : c.trades) putTrade(out, t);
        return;
    }
    // In a Futu stream a ticker never edits the book. A nonnegative count
    // denotes one atomic ladder update, even when no visible quantity changed.
    put(out, static_cast<int>(c.events.size()));
    int j = 0;
    for (const auto& e : c.events) {
        const bool trade = e.tradeIndex >= 0;
        if (e.kind != (trade ? 'T' : 'L') || e.sourceMs < 0 || (trade && e.changeEnd != j))
            fail("富途推送类型或时间无效");
        put(out, e.offsetNs);
        put(out, e.sequence);
        put(out, e.sourceMs);
        put(out, trade ? -1 : e.changeEnd - j);
        if (trade) putTrade(out, c.trades[e.tradeIndex]);
        while (j < e.changeEnd) {
            const auto& change = c.changes[j++];
            put(out, change.buy ? change.price : -change.price);
            put(out, change.after);
        }
    }
}

void getTrade(View& in, Column& c) {
    if (c.trades.size() >= Market::max_trades) fail("录制成交数量超限");
    const int price = get<int>(in), size = get<int>(in);
    const auto flags = get<unsigned char>(in);
    if (flags > 3) fail("录制成交方向无效");
    c.trades.push_back({price, size, bool(flags & 1), bool(flags & 2)});
}

// Check that replaying the deltas really produces the supplied closing book.
// At the start of a recording or after a gap, reverse the changes first.
// All updates in a single push take effect before checking its best quotes.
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
                    fail("事件盘口与时段末挂单不符");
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

// Recreate both dense and distant levels. The prior quantity and best prices
// are implied by the stream and need not be repeated for every event.
struct Book {
    std::map<int,int> bids, asks;
    int bid() const { return bids.empty() ? 0 : bids.rbegin()->first; }
    int ask() const { return asks.empty() ? 0 : asks.begin()->first; }

    void level(int tick, int size, Column* changes) {
        if (!tick || tick < -maxPrice || tick > maxPrice || size < 0 || size > maxDepth)
            fail("录制档位数据无效");
        auto& side = tick > 0 ? bids : asks;
        const int price = std::abs(tick);
        auto it = side.lower_bound(price);
        const bool present = it != side.end() && it->first == price;
        if (changes) changes->changes.push_back({price, present ? it->second : 0, size, tick > 0});
        else if (present || !size) fail("录制检查点档位重复或为空");
        if (present) {
            if (size) it->second = size;
            else side.erase(it);
        } else if (size) {
            if (side.size() >= sideLimit) fail("录制盘口档数超限");
            side.emplace_hint(it, price, size);
        }
    }
    void load(View& in) {
        bids.clear();
        asks.clear();
        while (const int tick = get<int>(in)) level(tick, get<int>(in), nullptr);
        if (ask() && bid() >= ask()) fail("录制检查点盘口交叉");
    }
    void payload(View& in, Column& c) {
        c.gap_center = get<double>(in);
        if (!(c.gap_center >= 0 && c.gap_center <= maxPrice)) fail("录制参考价格无效");
        if (!c.detailed()) {
            load(in);
            const int count = get<int>(in);
            if (count < 0 || count > Market::max_trades) fail("录制成交数量超限");
            for (int i = 0; i < count; ++i) getTrade(in, c);
        } else {
            const int count = get<int>(in);
            if (count < 0 || count > Column::max_events) fail("录制事件数量超限");
            c.events.reserve(count);
            for (int i = 0; i < count; ++i) {
                const int ns = get<int>(in);
                const auto sequence = get<std::uint64_t>(in);
                const auto sourceMs = get<Seq>(in);
                const int n = get<int>(in);
                if (sourceMs < 0 || n < -1 || n > Column::max_changes - static_cast<int>(c.changes.size()))
                    fail("录制事件数据无效");
                const int trade = n < 0 ? static_cast<int>(c.trades.size()) : -1;
                if (n < 0) getTrade(in, c);
                for (int j = 0; j < n; ++j) {
                    const int tick = get<int>(in);
                    level(tick, get<int>(in), &c);
                }
                c.events.push_back({ns, sequence, bid(), ask(), trade,
                    static_cast<int>(c.changes.size()), n < 0 ? 'T' : 'L', sourceMs});
            }
        }
    }
    void snapshot(Column& c) const {
        c.bid = bid();
        c.ask = ask();
        for (const auto& [price,size] : bids) {
            if (c.bid - price < Column::levels) c.bids[c.bid - price] = static_cast<float>(size);
            else c.extra_bids.emplace_back(price, static_cast<float>(size));
        }
        for (const auto& [price,size] : asks) {
            if (price - c.ask < Column::levels) c.asks[price - c.ask] = static_cast<float>(size);
            else c.extra_asks.emplace_back(price, static_cast<float>(size));
        }
        Market::validate(c);
    }
};
} // namespace

struct Writer::State {
    FilePtr file;
    Bytes raw, packed, frame;
    BookCheck book;
    EventSource source = EventSource::None;
    Seq first = 0, previous = -1, intervals = 0;
    U32 number = 0, count = 0;
    bool failed = false;

    void flush() {
        if (failed) fail("录制文件先前写入失败，未保存完整行情");
        if (!count) return;
        // A failed write may leave a partial block. Never retry it in close()
        // or report a successful finalization after a failed sync.
        failed = true;
        packed.resize(ZSTD_compressBound(raw.size()));
        const auto length = ZSTD_compress(packed.data(), packed.size(), raw.data(), raw.size(), 3);
        if (ZSTD_isError(length)) fail("录制压缩失败");
        packed.resize(length);
        Bytes header(blockMagic.begin(), blockMagic.end());
        put(header, number++);
        put(header, first);
        put(header, static_cast<U32>(source));
        put(header, count);
        put(header, static_cast<U32>(raw.size()));
        put(header, static_cast<U32>(packed.size()));
        put(header, checksum({packed.data(), packed.size()}));
        writeHeader(file.get(), header);
        writeBytes(file.get(), packed);
        syncBlock(file.get());
        failed = false;
        count = 0;
        raw.clear();
    }

    void append(const Column& c) {
        if (failed) fail("录制文件先前写入失败，无法继续");
        Market::validate(c);
        if (c.timestamp_ms <= previous || c.timestamp_ms >= maxTime || c.timestamp_ms % Market::interval_ms)
            fail("录制时间必须按 100 毫秒对齐并递增");
        // Count gaps exactly as the reader does. Even a recording stopped by
        // the length guard must still be readable up to its last valid frame.
        const auto span = previous < 0 ? 0 : c.timestamp_ms - previous;
        const auto advance = span && span <= 30 * 60 * 1000 ? span / Market::interval_ms : 1;
        if (intervals + advance > maxFrames) fail("录制已达 400 万个时间段，请开始新文件");
        if (c.throughNs != Column::durationNs || (c.detailed() && c.eventSource != EventSource::Futu))
            fail("此录制格式仅支持完整富途行情或快照");
        if (!(c.gap_center >= 0 && c.gap_center <= maxPrice)) fail("录制参考价格无效");
        if (previous >= 0 && c.eventSource != source) fail("录制过程中事件来源发生变化");
        source = c.eventSource;
        if (c.detailed()) book.validate(c);
        // BookCheck has proved continuity, so a silent observed interval
        // needs only a place in the block's time range. A push with zero
        // visible changes is still an event and must keep its timestamp.
        const bool silent = c.detailed() && c.events.empty() && !c.gap_center &&
                            (c.has_bid() || c.has_ask());
        frame.clear();
        if (!silent) putFrame(frame, c);
        const bool numbered = c.detailed() && !silent;
        const auto bytes = frame.size() + (numbered ? sizeof(U16) : 0);
        if (count && (c.timestamp_ms != previous + Market::interval_ms || raw.size() + bytes > maxBytes))
            flush();
        if (!count) {
            first = c.timestamp_ms;
            // The first recorded interval can begin mid-session. Reverse its
            // changes to recover the opening checkpoint, not the closing one.
            if (c.detailed()) putBook(raw, c.prefix(0, 1));
        }
        if (raw.size() + bytes > maxBytes) fail("单帧录制数据过大");
        if (numbered) put(raw, static_cast<U16>(count));
        raw.insert(raw.end(), frame.begin(), frame.end());
        previous = c.timestamp_ms;
        intervals += advance;
        if (++count == framesPerBlock) flush();
    }
};

Writer::Writer() = default;
Writer::~Writer() {
    try { close(); } catch (...) {} // Call close explicitly to report disk errors.
}

void Writer::open(const std::filesystem::path& path, const std::string& symbol) {
    if (!isRecordingPath(path)) fail("仅支持 .ddr 录制文件");
    if (state_) fail("录制正在进行");
    checkSymbol(symbol);
    auto state = std::make_unique<State>();
    // Manual and automatic DDR recordings both require exclusive creation.
#ifdef _WIN32
    std::FILE* file = nullptr;
    const auto error = _wfopen_s(&file, path.c_str(), L"wbx");
    state->file.reset(file);
#else
    state->file.reset(std::fopen(path.c_str(), "wbx"));
    const auto error = errno;
#endif
    if (!state->file) fail(error == EEXIST ? "录制文件已存在，请更换文件名" : "无法创建录制文件");
    Bytes header(magic.begin(), magic.end());
    header.insert(header.end(), symbol.begin(), symbol.end());
    header.resize(fileHeader - sizeof(U32));
    writeHeader(state->file.get(), header);
    if (std::fflush(state->file.get())) fail("录制文件表头写入失败");
    state_ = std::move(state);
}

void Writer::write(const Column& c) {
    if (!state_) fail("录制尚未开始");
    state_->append(c);
}

void Writer::close() {
    if (!state_) return;
    auto state = std::move(state_);
    state->flush();
    if (std::fclose(state->file.release())) fail("录制文件关闭或写入失败");
}

struct Reader::State {
    struct Block {
        Seq first, time, offset;
        U32 count, raw, packed, crc;
    };
    std::ifstream file;
    std::string symbol, warning;
    std::vector<Block> blocks;
    EventSource source = EventSource::None;
    Seq total = 0, cached = -1;
    std::vector<Column> columns;

    void readAt(Seq offset, char* data, std::size_t size) {
        file.seekg(offset);
        if (!file.read(data, static_cast<std::streamsize>(size))) fail("录制文件已截断或读取失败");
    }

    void load(const std::filesystem::path& path, std::stop_token stop) {
        file.open(path, std::ios::binary | std::ios::ate);
        if (!file) fail("无法打开录制文件");
        const Seq length = file.tellg();
        if (length < fileHeader) fail("录制文件头不完整");
        std::array<char,fileHeader> header{};
        readAt(0, header.data(), header.size());
        auto name = checkedHeader({header.data(),header.size()}, magic);
        while (!name.empty() && !name.back()) name.remove_suffix(1);
        checkSymbol(name);
        symbol = name;
        Seq offset = fileHeader, previous = -1, skipped = 0;
        while (offset < length) {
            if (stop.stop_requested()) fail("回放索引已取消");
            if (length - offset < blockHeader) break;
            std::array<char,blockHeader> buffer{};
            readAt(offset, buffer.data(), buffer.size());
            auto in = checkedHeader({buffer.data(),buffer.size()}, blockMagic);
            if (get<U32>(in) != blocks.size()) fail("录制数据块编号不连续");
            Block b{};
            b.time = get<Seq>(in);
            const auto type = get<U32>(in);
            b.count = get<U32>(in);
            b.raw = get<U32>(in);
            b.packed = get<U32>(in);
            b.crc = get<U32>(in);
            if (!b.count || b.count > framesPerBlock || !b.raw || b.raw > maxBytes ||
                !b.packed || b.packed > ZSTD_compressBound(b.raw) ||
                b.time <= previous || b.time % Market::interval_ms ||
                b.time > maxTime - Seq(b.count) * Market::interval_ms)
                fail("录制数据块长度或时间无效");
            if ((type != U32(EventSource::None) && type != U32(EventSource::Futu)) ||
                (!blocks.empty() && type != U32(source))) fail("录制事件来源无效");
            b.offset = offset + blockHeader;
            if (length - b.offset < b.packed) break;
            source = static_cast<EventSource>(type);
            if (previous >= 0) {
                const Seq gap = b.time - previous;
                if (gap > 30 * 60 * 1000) ++skipped;
                else total += gap / Market::interval_ms - 1;
            }
            b.first = total;
            total += b.count;
            if (total > maxFrames) fail("时间索引超过 400 万列，请分割文件");
            blocks.push_back(b);
            previous = b.time + Seq(b.count - 1) * Market::interval_ms;
            offset = b.offset + b.packed;
        }
        if (blocks.empty()) fail("没有完整的录制数据块");
        if (offset < length) warning = "已忽略录制文件末尾未写完的数据块";
        if (skipped) {
            if (!warning.empty()) warning += "。";
            warning += "回放跳过 " + std::to_string(skipped) + " 段超过 30 分钟的空档";
        }
    }

    const Block& block(Seq index) const {
        if (index < 0 || index >= total) throw std::out_of_range("回放位置越界");
        return *std::prev(std::upper_bound(blocks.begin(), blocks.end(), index,
            [](Seq i, const Block& b) { return i < b.first; }));
    }

    void decode(const Block& b) {
        Bytes packed(b.packed);
        readAt(b.offset, packed.data(), packed.size());
        if (checksum({packed.data(),packed.size()}) != b.crc) fail("录制数据块校验失败");
        if (ZSTD_getFrameContentSize(packed.data(), packed.size()) != b.raw ||
            ZSTD_findFrameCompressedSize(packed.data(), packed.size()) != b.packed)
            fail("录制压缩数据长度无效");
        Bytes raw(b.raw);
        if (ZSTD_decompress(raw.data(), raw.size(), packed.data(), packed.size()) != b.raw)
            fail("录制数据解压失败");
        View in(raw.data(), raw.size());
        Book book;
        const bool sparse = source == EventSource::Futu;
        if (sparse) book.load(in);
        // Only Futu blocks have a sparse list of zero-based frame numbers.
        // The end of that list may precede the end of the block by any
        // number of silent intervals, including the entire block.
        const auto nextFrame = [&](U32 minimum) -> U32 {
            if (in.empty()) return b.count;
            const U32 index = get<U16>(in);
            if (index < minimum || index >= b.count) fail("录制块内帧编号无效");
            return index;
        };
        U32 next = sparse ? nextFrame(0) : 0;
        cached = -1;
        columns.clear();
        columns.resize(b.count);
        for (U32 i = 0; i < b.count; ++i) {
            auto& c = columns[i];
            c.timestamp_ms = b.time + Seq(i) * Market::interval_ms;
            c.eventSource = source;
            if (sparse) {
                c.openBid = book.bid();
                c.openAsk = book.ask();
            }
            if (!sparse || i == next) {
                book.payload(in, c);
                if (sparse) next = nextFrame(i + 1);
            }
            book.snapshot(c);
        }
        if (!in.empty()) fail("录制数据块末尾有额外内容");
        cached = b.first;
    }
};

Reader::Reader() = default;
Reader::~Reader() = default;
void Reader::open(const std::filesystem::path& path, std::stop_token stop) {
    if (!isRecordingPath(path)) fail("仅支持 .ddr 录制文件");
    if (stop.stop_requested()) fail("回放索引已取消");
    auto state = std::make_unique<State>();
    state->load(path, stop);
    if (stop.stop_requested()) fail("回放索引已取消");
    state_ = std::move(state);
}

const std::string& Reader::symbol() const noexcept { return state_ ? state_->symbol : empty; }
const std::string& Reader::warning() const noexcept { return state_ ? state_->warning : empty; }
EventSource Reader::source() const noexcept { return state_ ? state_->source : EventSource::None; }
bool Reader::hasEvents() const noexcept { return source() != EventSource::None; }
Seq Reader::size() const noexcept { return state_ ? state_->total : 0; }

Seq Reader::timestamp_ms(Seq index) const {
    if (!state_) throw std::out_of_range("回放位置越界");
    const auto& b = state_->block(index);
    return b.time + (index - b.first) * Market::interval_ms;
}

Column Reader::read(Seq index) {
    if (!state_) throw std::out_of_range("回放位置越界");
    const auto& b = state_->block(index);
    if (state_->cached != b.first) state_->decode(b);
    if (index - b.first < b.count) return state_->columns[static_cast<std::size_t>(index - b.first)];
    // Short interruptions are empty intervals, never stale copies of the book.
    Column blank;
    blank.timestamp_ms = timestamp_ms(index);
    blank.eventSource = source();
    blank.gap_center = state_->columns.back().reference_tick();
    return blank;
}
} // namespace bm::recording
