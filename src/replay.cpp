#include "replay.hpp"
#include "recording.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace bm {
namespace {
using Seq = std::int64_t;
constexpr Seq blockSize = 1024;
const std::string empty;
} // namespace

struct Replay::State {
    recording::Reader reader;
    Seq position = -1;
    using Block = std::unordered_map<int, std::array<Seq, 3>>;
    std::vector<Block> blocks;

    // Verify each block once and count trades by price for random seeks.
    void load(const std::filesystem::path& path, std::stop_token stop) {
        reader.open(path, stop);
        Seq totalShares = 0;
        std::size_t aggregateCount = 0;
        for (Seq i = 0; i < reader.size(); ++i) {
            if (stop.stop_requested()) throw std::runtime_error("回放索引已取消");
            if (i % blockSize == 0) blocks.emplace_back();
            for (const auto& trade : reader.read(i).trades) {
                if (trade.size > std::numeric_limits<Seq>::max() - totalShares)
                    throw std::runtime_error("文件总股数溢出");
                totalShares += trade.size;
                auto [it, added] = blocks.back().try_emplace(trade.price);
                if (added && ++aggregateCount > 4'000'000)
                    throw std::runtime_error("价格索引过大，请分割文件");
                it->second[trade.neutral ? 2 : trade.buy] += trade.size;
            }
        }
    }
};

Replay::Replay() = default;
Replay::~Replay() = default;
Replay::Replay(Replay&&) noexcept = default;
Replay& Replay::operator=(Replay&&) noexcept = default;
void Replay::open(const std::filesystem::path& path, std::stop_token stop) {
    auto candidate = std::make_unique<State>();
    candidate->load(path, stop);
    if (stop.stop_requested()) throw std::runtime_error("回放索引已取消");
    state_ = std::move(candidate);
}

Seq Replay::size() const noexcept { return state_ ? state_->reader.size() : 0; }
Seq Replay::position() const noexcept { return state_ ? state_->position : -1; }
const std::string& Replay::symbol() const noexcept { return state_ ? state_->reader.symbol() : empty; }
const std::string& Replay::warning() const noexcept { return state_ ? state_->reader.warning() : empty; }
bool Replay::hasEvents() const noexcept { return state_ && state_->reader.hasEvents(); }
Seq Replay::timestamp_ms(Seq index) const {
    if (!state_) throw std::out_of_range("回放位置越界");
    return state_->reader.timestamp_ms(index);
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
        for (const auto& trade : state_->reader.read(i).trades) {
            if (trade.neutral) fresh.session_neutral_[trade.price] += trade.size;
            else fresh.session_volume_[trade.price][trade.buy] += trade.size;
        }
    }
    for (auto i = first; i <= index; ++i)
        fresh.commit(std::make_shared<const Column>(state_->reader.read(i)));
    out = std::move(fresh);
    state_->position = index;
}

bool Replay::read_next(Column& out) {
    if (position() + 1 >= size()) return false;
    out = state_->reader.read(position() + 1);
    ++state_->position;
    return true;
}

bool Replay::step(Market& out) {
    if (position() + 1 >= size()) return false;
    if (out.last() != position())
        throw std::logic_error("请先定位回放到目标行情窗口");
    out.commit(std::make_shared<const Column>(state_->reader.read(position() + 1)));
    ++state_->position;
    return true;
}

Recorder::Recorder() = default;
Recorder::~Recorder() = default;
Recorder::Recorder(Recorder&&) noexcept = default;
Recorder& Recorder::operator=(Recorder&&) noexcept = default;

void Recorder::startNew(const std::filesystem::path& path, const std::string& symbol) {
    if (active()) throw std::runtime_error("录制正在进行");
    auto writer = std::make_unique<recording::Writer>();
    writer->open(path, symbol);
    writer_ = std::move(writer);
}

void Recorder::write(const Column& column) {
    if (!active()) throw std::runtime_error("录制尚未开始");
    writer_->write(column);
}

void Recorder::stop() {
    if (auto writer = std::move(writer_)) writer->close();
}

bool Recorder::active() const noexcept { return bool(writer_); }

} // namespace bm
