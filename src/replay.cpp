#include "replay.hpp"
#include "event_io.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace bm {
namespace {

using Seq = std::int64_t;
using View = std::string_view;
using namespace std::chrono;
constexpr std::size_t maxLine = 1024 * 1024;
constexpr Seq blockSize = 1024;

[[noreturn]] void error(const std::string& reason) { throw std::runtime_error(reason); }
[[noreturn]] void line_error(Seq line, const std::string& reason) {
    error("CSV 第 " + std::to_string(line) + " 行：" + reason);
}

View trim(View value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    return value;
}

std::string lower(View value) {
    std::string text(value);
    for (auto& ch : text) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return text;
}

View take(View& rest, char delimiter) {
    const auto split = rest.find(delimiter);
    const auto item = trim(rest.substr(0, split));
    if (split == View::npos) rest = {};
    else rest.remove_prefix(split + 1);
    return item;
}

struct Fields {
    std::array<View, 32> values{};
    int count = 0;
    explicit Fields(View line) {
        while (true) {
            if (count == static_cast<int>(values.size())) error("列数过多");
            View value;
            bool more = false;
            if (line.starts_with('"')) {
                const auto close = line.find('"', 1);
                if (close == View::npos) error("引号不完整");
                value = line.substr(1, close - 1);
                line.remove_prefix(close + 1);
                more = !line.empty();
                if (more && !line.starts_with(',')) error("引号后需要逗号");
                if (more) line.remove_prefix(1);
            } else {
                more = line.find(',') != View::npos;
                value = take(line, ',');
            }
            if (value.find('"') != View::npos) error("引号不完整或含不支持的嵌套内容");
            values[count++] = trim(value);
            if (!more) break;
        }
    }
    View operator[](int index) const { return index < 0 ? View{} : values[index]; }
};

void validate_symbol(View symbol) {
    if (symbol.empty() || symbol.size() > 32) error("证券代码应为 1 至 32 个字符");
    for (const auto ch : symbol) {
        if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            ch == '.' || ch == '-' || ch == '_') continue;
        error("证券代码包含无效字符");
    }
    if (symbol.front() == '.' || symbol.front() == '-' || symbol.front() == '_')
        error("证券代码应以字母或数字开头");
}

int number(View text, int maximum, const char* problem) {
    int value = 0;
    const auto first = text.data();
    if (text.empty() || text.front() < '0' || text.front() > '9') error(problem);
    const auto end = first + text.size();
    const auto parsed = std::from_chars(first, end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value > maximum) error(problem);
    return value;
}

int shares(View text, bool depth) {
    if (const auto dot = text.find('.'); dot != View::npos) {
        const auto tail = text.substr(dot + 1);
        if (tail.empty() || tail.find_first_not_of('0') != View::npos) error("股数含非整数部分");
        text = text.substr(0, dot);
    }
    const int value = number(text, depth ? 16777216 : std::numeric_limits<int>::max(), "股数必须为范围内的正整数");
    if (value == 0) error("股数必须为正整数");
    return value;
}

int price(View text) {
    constexpr auto problem = "美股价格必须为正数且符合 0.01 美元档距";
    const auto dot = text.find('.');
    const int dollars = number(text.substr(0, dot), 10000000, problem);
    int cents = 0;
    if (dot != View::npos) {
        auto fraction = text.substr(dot + 1);
        while (fraction.size() > 2 && fraction.back() == '0') fraction.remove_suffix(1);
        if (fraction.size() > 2) error(problem);
        cents = number(fraction, 99, problem) * (fraction.size() == 1 ? 10 : 1);
    }
    const int ticks = dollars * 100 + cents;
    if (ticks <= 0 || ticks > 1000000000) error(problem);
    return ticks;
}

Trade make_trade(View p, View q, View direction) {
    const auto name = lower(direction);
    const bool buy = name == "b" || name == "buy" || name == "买" || name == "主买" || name == "主动买入";
    const bool sell = name == "s" || name == "sell" || name == "卖" || name == "主卖" || name == "主动卖出";
    const bool neutral = name == "n" || name == "neutral" || name == "unknown" || name == "中性" || name == "未知";
    if (!buy && !sell && !neutral) error("成交方向应为 B、S 或 N");
    return {price(p), shares(q, false), buy, neutral};
}

Seq parse_time(View text) {
    constexpr auto problem = "时间应为美东当地 YYYY-MM-DD HH:mm:ss 或带 1 至 3 位毫秒";
    if (text.size() < 19 || text.size() > 23 || text[4] != '-' || text[7] != '-' ||
        (text[10] != ' ' && text[10] != 'T') || text[13] != ':' || text[16] != ':') error(problem);
    auto part = [&](int offset, int width, int max) { return number(text.substr(offset, width), max, problem); };
    const int yearValue = part(0, 4, 9999);
    const year_month_day date{year{yearValue}, month{static_cast<unsigned>(part(5, 2, 12))},
                              day{static_cast<unsigned>(part(8, 2, 31))}};
    if (yearValue < 1970 || !date.ok()) error("日期无效");
    int ms = 0;
    if (text.size() > 19) {
        if (text[19] != '.' && text[19] != ':') error(problem);
        ms = number(text.substr(20), 999, problem);
        for (auto n = text.size(); n < 23; ++n) ms *= 10;
    }
    return duration_cast<milliseconds>(sys_days{date}.time_since_epoch()).count()
        + ((part(11, 2, 23) * 60 + part(14, 2, 59)) * 60 + part(17, 2, 59)) * 1000 + ms;
}

std::string format_time(Seq value) {
    if (value < 0 || value >= 253402300800000LL || value % Market::interval_ms)
        error("录制列须带有对齐至 100 毫秒的有效时间");
    const sys_time<milliseconds> point{milliseconds{value}};
    const auto start = floor<days>(point);
    const year_month_day date{start};
    const auto time = static_cast<int>(value % 86400000);
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "%04d-%02u-%02u %02d:%02d:%02d.%03d",
                  static_cast<int>(date.year()), static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()),
                  time / 3600000, time / 60000 % 60, time / 1000 % 60, time % 1000);
    return buffer;
}

// Optional ITCH ledger. Consume it in lockstep with the main index and keep a
// bounded, immutable copy. A malformed tail invalidates *all* earlier matches.
class PrintAudit {
    struct Verified {
        PrintInfo info;
        Trade original;
    };
    static constexpr int maxPrints = 1'000'000;
    std::vector<Verified> verified_;
    std::ifstream input_;
    std::array<char, 512> buffer_{};
    int line_ = 0;
    std::string warning_;

    void reject(const std::exception& ex) {
        if (input_.is_open()) input_.close();
        std::vector<Verified>().swap(verified_);
        warning_ = "已忽略逐笔核对表";
        if (line_) warning_ += "第 " + std::to_string(line_) + " 行";
        warning_ += "（" + std::string(ex.what()) + "）";
    }

    View read() {
        ++line_;
        input_.getline(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
        const auto n = input_.gcount();
        if (input_.bad() || (input_.fail() && !input_.eof())) error("读取失败或行过长");
        if (!n) error("缺少成交记录");
        View text(buffer_.data(), static_cast<std::size_t>(n - (input_.eof() ? 0 : 1)));
        if (text.ends_with('\r')) text.remove_suffix(1);
        return text;
    }

    static std::uint64_t id(View text) {
        std::uint64_t value = 0;
        if (text.empty()) error("缺少序号或成交编号");
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end) error("序号或成交编号无效");
        return value;
    }

    static Seq fixed_price(View text, int digits) {
        constexpr auto bad = "价格格式或范围无效";
        const auto dot = text.find('.');
        if (dot == View::npos || text.size() - dot - 1 != static_cast<std::size_t>(digits)) error(bad);
        const Seq scale = digits == 4 ? 10000 : 100;
        const Seq value = number(text.substr(0, dot), 10000000, bad) * scale +
                          number(text.substr(dot + 1), 9999, bad);
        if (value <= 0 || value > 10000000 * scale) error(bad);
        return value;
    }

    PrintInfo parse(View frame, View symbol, const Trade& trade) {
        const Fields row(read());
        if (row.count != 12 || row[11] != symbol || row[9] != frame)
            error("列数、代码或所属帧与回放不符");
        // The first fractional digit identifies the 100 ms bin. Parse the
        // remaining eight digits as an offset without epoch-ns overflow.
        if (row[0].size() != 29 || !row[0].starts_with(frame.substr(0, 21)))
            error("原始成交时间不在所属帧内");
        PrintInfo info;
        info.offsetNs = number(row[0].substr(21), 99999999, "原始成交时间无效");
        const Seq raw = fixed_price(row[1], 4);
        if (fixed_price(row[10], 2) != trade.price || (raw + 50) / 100 != trade.price)
            error("原始价格或美分价与回放不符");
        info.subcent = static_cast<int>(raw - Seq{trade.price} * 100);
        const char side = trade.neutral ? 'N' : trade.buy ? 'B' : 'S';
        if (number(row[2], std::numeric_limits<int>::max(), "成交股数无效") != trade.size ||
            row[3].size() != 1 || row[3][0] != side) error("股数或成交方向与回放不符");
        info.bid = row[4].empty() ? 0 : fixed_price(row[4], 4);
        info.ask = row[5].empty() ? 0 : fixed_price(row[5], 4);
        if (info.bid && info.ask && info.bid >= info.ask) error("成交前买卖一价无效");
        if (row[6].size() != 1 || (trade.neutral ? View("PQ") : View("EC")).find(row[6][0]) == View::npos)
            error("消息类型与方向不符");
        info.type = row[6][0];
        info.sequence = id(row[7]);
        info.match = id(row[8]);
        if (!verified_.empty() && info.sequence <= verified_.back().info.sequence) error("消息序号未递增");
        return info;
    }

public:
    void open(std::filesystem::path path) {
        try {
            path.replace_extension(".prints.csv");
            std::error_code ec;
            const bool exists = std::filesystem::exists(path, ec);
            if (ec) error("无法检查核对表");
            if (!exists) return;
            const auto bytes = std::filesystem::file_size(path, ec);
            if (ec || bytes > 128 * 1024 * 1024) error("无法读取或超过 128 MiB");
            input_.open(path, std::ios::binary);
            if (!input_) error("无法打开文件");
            if (read() != "timestamp,price,shares,side,bid,ask,type,seq,match,frame,csv_price,symbol")
                error("表头不符");
            verified_.reserve(static_cast<std::size_t>(std::min<std::uintmax_t>(bytes / 96, maxPrints)));
        } catch (const std::exception& ex) { reject(ex); }
    }

    int consume(const Column& column, View symbol) {
        if (input_.is_open() && !column.trades.empty()) {
            try {
                const auto frame = format_time(column.timestamp_ms);
                int previous = -1;
                for (const auto& trade : column.trades) {
                    if (verified_.size() >= maxPrints) error("超过 100 万笔");
                    const auto info = parse(frame, symbol, trade);
                    if (info.offsetNs < previous) error("成交时间倒序");
                    previous = info.offsetNs;
                    verified_.push_back({info, trade});
                }
            } catch (const std::exception& ex) { reject(ex); }
        }
        return static_cast<int>(verified_.size());
    }

    void finish(std::string& warning) {
        if (input_.is_open()) {
            try {
                ++line_;
                if (input_.peek() != std::char_traits<char>::eof() || input_.bad()) error("多余记录或读取失败");
                input_.close();
            } catch (const std::exception& ex) { reject(ex); }
        }
        if (!warning_.empty()) {
            if (!warning.empty()) warning += "。";
            warning += warning_;
        }
    }

    void attach(Column& column, int begin, int end) const {
        if (verified_.empty()) return;
        constexpr auto changed = "文件成交已变化，请重新打开";
        if (column.trades.size() != static_cast<std::size_t>(end - begin)) error(changed);
        column.prints.reserve(column.trades.size());
        for (int i = begin; i < end; ++i) {
            const auto& [info, original] = verified_[i];
            const auto& trade = column.trades[i - begin];
            if (trade.price != original.price || trade.size != original.size ||
                trade.buy != original.buy || trade.neutral != original.neutral) error(changed);
            column.prints.push_back(info);
        }
    }
    bool matched() const { return !verified_.empty(); }
};

struct Format {
    int n = 0;
    int time = -1, symbol = -1, bids = -1, asks = -1, trades = -1, end = -1;
    int bid = -1, bidSize = -1, ask = -1, askSize = -1, trade = -1, size = -1, side = -1;

    void parse_header(View line) {
        if (line.starts_with("\xEF\xBB\xBF")) line.remove_prefix(3);
        const Fields fields(line);
        n = fields.count;
        for (int i = 0; i < n; ++i) {
            const auto key = lower(fields[i]);
            auto set = [&](int& slot) {
                if (slot >= 0) error("重复列名 " + key);
                slot = i;
            };
            if (key == "timestamp" || key == "time" || key == "时间" || key == "日期时间") set(time);
            else if (key == "symbol" || key == "ticker" || key == "code" || key == "代码" || key == "证券代码") set(symbol);
            else if (key == "bids") set(bids);
            else if (key == "asks") set(asks);
            else if (key == "trades") set(trades);
            else if (key == "end") set(end);
            else if (key == "bid" || key == "买一价") set(bid);
            else if (key == "bid_size" || key == "买一量") set(bidSize);
            else if (key == "ask" || key == "卖一价") set(ask);
            else if (key == "ask_size" || key == "卖一量") set(askSize);
            else if (key == "price" || key == "trade_price" || key == "价格" || key == "成交价") set(trade);
            else if (key == "trade_size" || key == "size" || key == "volume" || key == "成交量") set(size);
            else if (key == "side" || key == "direction" || key == "ticker_direction" || key == "方向") set(side);
            else if (key == "name" || key == "turnover" || key == "sequence" || key == "type" ||
                     key == "exchange" || key == "ticker_type" || key == "push_data_type" ||
                     key == "名称" || key == "成交额" || key == "序号" || key == "交易所") continue;
            else error("不支持的列名 " + key.substr(0, 60));
        }
        if (time < 0 || symbol < 0) error("缺少时间或证券代码列");
        if (bids >= 0 || asks >= 0 || trades >= 0 || end >= 0) {
            if (bids < 0 || asks < 0 || trades < 0 || n != (end >= 0 ? 6 : 5) || (end >= 0 && end != n - 1))
                error("多档表需要 timestamp,symbol,bids,asks,trades 和可选尾列 end");
        } else {
            const int quotes = (bid >= 0) + (ask >= 0) + (bidSize >= 0) + (askSize >= 0);
            const int prints = (trade >= 0) + (size >= 0) + (side >= 0);
            if ((quotes && quotes != 4) || (prints && prints != 3) || !(quotes || prints))
                error("请提供完整的买一卖一字段或成交价格、股数、方向");
        }
    }
};

void parse_book(View text, Column& column, bool buy) {
    auto& best = buy ? column.bid : column.ask;
    auto& side = buy ? column.bids : column.asks;
    auto& extra = buy ? column.extra_bids : column.extra_asks;
    int previous = 0;
    if (text.ends_with('|')) error("盘口末尾缺少档位");
    while (!text.empty()) {
        View level = take(text, '|');
        const int p = price(take(level, ':'));
        const auto qty = static_cast<float>(shares(level, true));
        if (!best) best = p;
        if (previous && (buy ? p >= previous : p <= previous)) error("盘口档位必须从近到远排列，且不得重复");
        previous = p;
        const int depth = buy ? best - p : p - best;
        if (depth < Column::levels) side[depth] = qty;
        else {
            if (extra.size() >= Column::max_extra) error("远端档位数量超过限制");
            extra.emplace_back(p, qty);
        }
    }
    if (buy) std::reverse(extra.begin(), extra.end());
}

void parse_multi(const Fields& row, const Format& f, Column& out) {
    parse_book(row[f.bids], out, true);
    parse_book(row[f.asks], out, false);
    auto trades = row[f.trades];
    if (trades.ends_with('|')) error("末尾缺少成交");
    while (!trades.empty()) {
        if (out.trades.size() >= Market::max_trades) error("单列成交笔数超过限制");
        auto record = take(trades, '|');
        const auto p = take(record, ':');
        const auto q = take(record, ':');
        out.trades.push_back(make_trade(p, q, record));
    }
}

void parse_simple(const Fields& row, const Format& f, Column& out) {
    const bool book = !row[f.bid].empty() || !row[f.bidSize].empty() || !row[f.ask].empty() || !row[f.askSize].empty();
    const bool print = !row[f.trade].empty() || !row[f.size].empty() || !row[f.side].empty();
    if (!book && !print) error("该行没有报价或成交");
    if (book) {
        auto side = [&](View p, View q, int& best, float& quantity) {
            const bool blank = p.empty() && q.empty();
            best = blank ? 0 : price(p);
            quantity = blank ? 0.f : static_cast<float>(shares(q, true));
        };
        side(row[f.bid], row[f.bidSize], out.bid, out.bids[0]);
        side(row[f.ask], row[f.askSize], out.ask, out.asks[0]);
        if (out.has_bid() && out.has_ask() && out.bid >= out.ask) error("买一价必须低于卖一价");
    }
    if (print) {
        if (out.trades.size() >= Market::max_trades) error("单列成交笔数超过限制");
        out.trades.push_back(make_trade(row[f.trade], row[f.size], row[f.side]));
    }
}

std::string encode(const Column& column, const std::string& symbol) {
    std::string result = format_time(column.timestamp_ms);
    result += ',' + symbol + ',';
    auto level = [&](int tick, int size) {
        if (tick <= 0 || tick > 1000000000) error("录制价格超出范围");
        if (result.back() != ',') result += '|';
        result += std::to_string(tick / 100);
        result += '.';
        if (tick % 100 < 10) result += '0';
        result += std::to_string(tick % 100);
        result += ':';
        result += std::to_string(size);
    };
    for (int i = 0; i < Column::levels; ++i)
        if (column.bids[i]) level(column.bid - i, static_cast<int>(column.bids[i]));
    for (auto i = column.extra_bids.rbegin(); i != column.extra_bids.rend(); ++i)
        level(i->first, static_cast<int>(i->second));
    result += ',';
    for (int i = 0; i < Column::levels; ++i)
        if (column.asks[i]) level(column.ask + i, static_cast<int>(column.asks[i]));
    for (auto [p, q] : column.extra_asks) level(p, static_cast<int>(q));
    result += ',';
    for (const auto& trade : column.trades) {
        level(trade.price, trade.size);
        result += trade.neutral ? ":N" : (trade.buy ? ":B" : ":S");
    }
    result += ",OK\n";
    return result;
}

const std::string empty;
} // namespace

struct Replay::State {
    struct Entry {
        Seq offset, time, line;
        double anchor;
        int rows = 0;
        int printEnd = 0;
    };
    using Block = std::unordered_map<int, std::array<Seq, 3>>;
    std::ifstream file;
    std::vector<Entry> index;
    std::vector<Block> blocks;
    std::string symbol, warning;
    Seq position = -1;
    Format format;
    PrintAudit audit;
    event_io::Reader events;
    std::array<char, maxLine + 2> buffer{};
    Seq offset = 0;

    bool line(View& text) {
        file.getline(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = file.gcount();
        if (file.bad()) error("读取文件失败");
        if (file.fail() && !file.eof()) error("单行超过 1 MiB");
        if (count == 0) return false;
        offset += count;
        text = View(buffer.data(), static_cast<std::size_t>(count - (file.eof() ? 0 : 1)));
        if (text.ends_with('\r')) text.remove_suffix(1);
        if (text.find('\0') != View::npos) error("请使用 UTF-8 CSV 文件");
        return true;
    }

    void decode(const Fields& fields, Column& column) const {
        if (fields.count != format.n) error("字段数量与表头不符");
        if (fields[format.symbol] != symbol) error("同一文件中只能有一个证券代码");
        if (format.end >= 0 && fields[format.end] != "OK") error("录制行缺少 OK 结束标记");
        if (format.bids >= 0) parse_multi(fields, format, column);
        else parse_simple(fields, format, column);
    }

    void load(const std::filesystem::path& path, const std::stop_token& stop) {
        file.open(path, std::ios::binary);
        if (!file) error("无法打开历史文件");
        Seq lineNo = 1;
        try {
            View text;
            if (!line(text)) error("文件为空");
            format.parse_header(text);
            audit.open(path);
            if (format.bids >= 0) events.open(path);
            Column column;
            Seq previous = -1;
            Seq totalShares = 0;
            Seq skipped = 0;
            std::size_t aggregateCount = 0;
            auto finish = [&] {
                if (index.empty()) return;
                if (format.bids < 0) Market::validate(column); // Multi-depth rows already validated.
                index.back().printEnd = audit.consume(column, symbol);
                if (events.active()) {
                    const int begin = index.size() > 1 ? index[index.size()-2].printEnd : 0;
                    audit.attach(column, begin, index.back().printEnd);
                    events.consume(column, symbol, index.size()-1);
                }
                if ((index.size() - 1) % blockSize == 0) blocks.emplace_back();
                auto& block = blocks.back();
                for (const auto& trade : column.trades) {
                    if (trade.size > std::numeric_limits<Seq>::max() - totalShares) error("文件总股数溢出");
                    totalShares += trade.size;
                    auto [it, added] = block.try_emplace(trade.price);
                    if (added && ++aggregateCount > 4000000) error("价格索引过大，请分割文件");
                    it->second[trade.neutral ? 2 : trade.buy] += trade.size;
                }
            };
            while (true) {
                // The candidate is private to open(). Returning on cancellation
                // lets the caller report it separately from CSV parsing errors.
                if (stop.stop_requested()) return;
                const auto start = offset;
                ++lineNo;
                if (!line(text)) break;
                if (format.end >= 0 && file.eof() && !text.ends_with(",OK")) {
                    warning = "已忽略录制文件最后一条未写完的记录（第 " + std::to_string(lineNo) + " 行）";
                    break;
                }
                const Fields fields(text);
                if (fields.count != format.n) error("字段数量与表头不符");
                if (symbol.empty()) {
                    validate_symbol(fields[format.symbol]);
                    symbol = fields[format.symbol];
                }
                const auto raw = parse_time(fields[format.time]);
                if (raw < previous) error("时间必须按先后顺序排列");
                previous = raw;
                const auto time = raw - raw % Market::interval_ms;
                if (format.bids >= 0 && (raw != time || column.timestamp_ms == time))
                    error("多档快照须按 100 毫秒对齐，且每个时间只允许一行");
                if (time != column.timestamp_ms) {
                    finish();
                    const double anchor = column.reference_tick();
                    const auto gap = index.empty() ? 0 : time - column.timestamp_ms;
                    const bool collapse = gap > 30 * 60 * 1000;
                    const auto missing = collapse || !gap ? 0 : gap / Market::interval_ms - 1;
                    if (index.size() + static_cast<std::size_t>(missing) >= 4000000)
                        error("时间索引超过 400 万列，请分割文件");
                    if (collapse) ++skipped;
                    for (Seq j = 1; j <= missing; ++j) {
                        if (stop.stop_requested()) return;
                        if (index.size() % blockSize == 0) blocks.emplace_back();
                        index.push_back({-1, column.timestamp_ms + j * Market::interval_ms, lineNo, anchor,
                                         0, index.back().printEnd});
                    }
                    index.push_back({start, time, lineNo, anchor});
                    column = Column{};
                    column.timestamp_ms = time;
                    column.gap_center = anchor;
                }
                if (++index.back().rows > 16384) error("单个时间段的行数超过限制");
                decode(fields, column);
                if (format.bids >= 0) Market::validate(column);
            }
            if (index.empty()) error("没有完整的行情记录");
            finish();
            if (skipped) {
                if (!warning.empty()) warning += "。";
                warning += "回放跳过 " + std::to_string(skipped) + " 段超过 30 分钟的空档";
            }
            audit.finish(warning);
            events.finish(warning, audit.matched());
        } catch (const std::exception& ex) {
            line_error(lineNo, ex.what());
        }
    }

    Column read(Seq sequence) {
        const auto& entry = index.at(static_cast<std::size_t>(sequence));
        Column column;
        column.timestamp_ms = entry.time;
        column.gap_center = entry.anchor;
        if (entry.offset == -1) {
            // A blank interval has no sides, events or trades. Keep the
            // playback clock in event mode when crossing it.
            column.eventSource = events.source();
            return column;
        }
        if (offset != entry.offset || !file.good()) {
            file.clear();
            file.seekg(entry.offset, std::ios::beg);
            if (!file) line_error(entry.line, "无法跳转到历史文件指定位置");
            offset = entry.offset;
        }
        for (int row = 0; row < entry.rows; ++row) {
            try {
                View text;
                if (!line(text)) error("文件已截断，请重新打开");
                const Fields fields(text);
                const auto raw = parse_time(fields[format.time]);
                if (raw - raw % Market::interval_ms != entry.time) error("文件时间已变化，请重新打开");
                decode(fields, column);
            } catch (const std::exception& ex) {
                line_error(entry.line + row, ex.what());
            }
        }
        try {
            const int begin = sequence ? index[static_cast<std::size_t>(sequence - 1)].printEnd : 0;
            audit.attach(column, begin, entry.printEnd);
            events.attach(column, static_cast<std::size_t>(sequence));
            Market::validate(column);
        } catch (const std::exception& ex) {
            line_error(entry.line, ex.what());
        }
        return column;
    }
};

Replay::Replay() = default;
Replay::~Replay() = default;
Replay::Replay(Replay&&) noexcept = default;
Replay& Replay::operator=(Replay&&) noexcept = default;
void Replay::open(const std::filesystem::path& path, std::stop_token stop) {
    if (stop.stop_requested()) error("回放索引已取消");
    auto candidate = std::make_unique<State>();
    candidate->load(path, stop);
    if (stop.stop_requested()) error("回放索引已取消");
    state_ = std::move(candidate);
}

Seq Replay::size() const noexcept { return state_ ? static_cast<Seq>(state_->index.size()) : 0; }
Seq Replay::position() const noexcept { return state_ ? state_->position : -1; }
const std::string& Replay::symbol() const noexcept { return state_ ? state_->symbol : empty; }
const std::string& Replay::warning() const noexcept { return state_ ? state_->warning : empty; }
bool Replay::hasEvents() const noexcept { return state_ && state_->events.active(); }
Seq Replay::timestamp_ms(Seq index) const {
    if (index < 0 || index >= size()) throw std::out_of_range("回放位置越界");
    return state_->index[static_cast<std::size_t>(index)].time;
}

void Replay::seek(Market& out, Seq index) {
    if (index < 0 || index >= size()) throw std::out_of_range("回放位置越界");
    Market fresh;
    fresh.set_heat_scale(out.heat_scale());
    const auto first = std::max<Seq>(0, index - Market::capacity + 1);
    fresh.next_ = first;
    // Compact per-price aggregates cover the prefix. Decode at most one
    // partial block plus the chart window, even for multi-hour recordings.
    for (Seq b = 0; b < first / blockSize; ++b) {
        for (const auto& [tick, sums] : state_->blocks[static_cast<std::size_t>(b)]) {
            auto& pair = fresh.session_volume_[tick];
            pair[0] += sums[0];
            pair[1] += sums[1];
            if (sums[2]) fresh.session_neutral_[tick] += sums[2];
        }
    }
    for (auto i = first / blockSize * blockSize; i < first; ++i) {
        for (const auto& trade : state_->read(i).trades) {
            if (trade.neutral) fresh.session_neutral_[trade.price] += trade.size;
            else fresh.session_volume_[trade.price][trade.buy] += trade.size;
        }
    }
    for (auto i = first; i <= index; ++i)
        fresh.commit(std::make_shared<const Column>(state_->read(i)));
    out = std::move(fresh);
    state_->position = index;
}

bool Replay::read_next(Column& out) {
    if (position() + 1 >= size()) return false;
    out = state_->read(position() + 1);
    ++state_->position;
    return true;
}

bool Replay::step(Market& out) {
    if (position() + 1 >= size()) return false;
    if (out.last() != position())
        throw std::logic_error("请先定位回放到目标行情窗口");
    out.commit(std::make_shared<const Column>(state_->read(position() + 1)));
    ++state_->position;
    return true;
}

struct Recorder::State {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file{nullptr, std::fclose};
    std::filesystem::path path;
    event_io::Writer events;
    std::string symbol;
    Seq previous = -1;
    int pending = 0;
    steady_clock::time_point flushed = steady_clock::now();
};

Recorder::Recorder() = default;
Recorder::~Recorder() = default;
Recorder::Recorder(Recorder&&) noexcept = default;
Recorder& Recorder::operator=(Recorder&&) noexcept = default;

void Recorder::start(const std::filesystem::path& path, const std::string& symbol) {
    open(path, symbol, false);
}

void Recorder::startNew(const std::filesystem::path& path, const std::string& symbol) {
    open(path, symbol, true);
}

void Recorder::open(const std::filesystem::path& path, const std::string& symbol, bool exclusive) {
    if (active()) error("录制正在进行");
    validate_symbol(symbol);
    auto target = std::make_unique<State>();
    target->symbol = symbol;
    target->path = path;
    if (std::filesystem::exists(event_io::companion(path)))
        error("同名逐事件文件已存在，请更换录制文件名");
    if (exclusive && std::filesystem::exists(std::filesystem::path(path).replace_extension(".prints.csv")))
        error("同名逐笔核对表已存在，请更换录制文件名");
    // Keep the handle returned by exclusive creation for the entire recording.
#ifdef _WIN32
    std::FILE* file = nullptr;
    const auto failure = _wfopen_s(&file, path.c_str(), exclusive ? L"wbx" : L"wb");
#else
    auto* file = std::fopen(path.c_str(), exclusive ? "wbx" : "wb");
    const auto failure = errno;
#endif
    if (!file) {
        if (exclusive && failure == EEXIST) error("同名录制文件已存在，请更换录制文件名");
        error("无法创建录制文件，请检查目录和写入权限");
    }
    target->file.reset(file);
    if (std::fputs("timestamp,symbol,bids,asks,trades,end\n", file) == EOF || std::fflush(file) != 0)
        error("写入录制表头失败");
    state_ = std::move(target);
}

void Recorder::write(const Column& column) {
    if (!active()) error("录制尚未开始");
    Market::validate(column);
    if (column.timestamp_ms <= state_->previous) error("录制时间必须递增");
    if (state_->previous < 0) state_->events.open(state_->path,state_->symbol,column.eventSource);
    state_->events.write(column);
    auto* file = state_->file.get();
    const auto line = encode(column, state_->symbol);
    if (std::fwrite(line.data(), 1, line.size(), file) != line.size())
        error("写入录制文件失败，请检查磁盘空间");
    const auto now = steady_clock::now();
    if (++state_->pending >= 10 || now - state_->flushed >= seconds{1} || state_->previous < 0) {
        if (std::fflush(file) != 0) error("写入录制文件失败，请检查磁盘空间");
        state_->events.flush();
        state_->flushed = now;
        state_->pending = 0;
    }
    state_->previous = column.timestamp_ms;
}

void Recorder::stop() {
    if (!state_) return;
    auto target = std::move(state_);
    const auto status = std::fclose(target->file.release());
    target->events.close();
    if (status != 0) error("录制文件关闭或写入失败");
}

bool Recorder::active() const noexcept { return state_ && state_->file; }

} // namespace bm
