#include "market.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace bm {
namespace {

std::size_t snapshotBytes(const Column& c) {
    return sizeof(Column) + sizeof(std::shared_ptr<const Column>) +
           c.trades.capacity() * sizeof(Trade) +
           c.events.capacity() * sizeof(BookEvent) + c.changes.capacity() * sizeof(DepthChange) +
           (c.extra_bids.capacity() + c.extra_asks.capacity()) * sizeof(Column::Sparse::value_type);
}

void check_profile(std::int64_t first, std::int64_t last, std::int64_t sequence, int low, std::size_t size) {
    if (sequence < first || sequence > last) throw std::out_of_range("Unknown column");
    constexpr std::int64_t max_price = std::numeric_limits<int>::max();
    if (size > static_cast<std::size_t>(max_price - low + 1))
        throw std::out_of_range("Price range exceeds integer ticks");
}

} // namespace

// Rewind only the changed prices from the closing book. Unchanged distant
// levels stay sorted. No later trades or quote changes enter the result.
Column Column::prefix(std::size_t count, int until) const {
    if (!detailed() || count > events.size() || until < 1 || until > throughNs ||
        (count && events[count-1].offsetNs >= until))
        throw std::invalid_argument("Invalid event boundary");
    Column out;
    out.timestamp_ms = timestamp_ms;
    out.eventSource = eventSource;
    out.openBid = openBid;
    out.openAsk = openAsk;
    out.throughNs = until;
    out.bid = bidAt(count);
    out.ask = askAt(count);
    out.gap_center = gap_center;
    const auto n = tradeCount(count);
    out.trades.assign(trades.begin(), trades.begin() + n);
    out.events.assign(events.begin(), events.begin() + count);
    out.changes.assign(changes.begin(), changes.begin() + changeEnd(count));
    const auto restore = [&](bool buy, int best, auto& dense, auto& far) {
        if (!best) return;
        const auto& side = buy ? bids : asks;
        const auto& extra = buy ? extra_bids : extra_asks;
        const int sign = buy ? -1 : 1;
        const int close = buy ? bid : ask;
        std::unordered_map<int,int> prior;
        for (std::size_t i = out.changes.size(); i < changes.size(); ++i) {
            const auto& d = changes[i];
            if (d.buy == buy) prior.try_emplace(d.price, d.before);
        }
        far.reserve(extra.size() + 16);
        const auto add = [&](int price, float size) {
            const int j = (price - best) * sign;
            if (size <= 0 || j < 0) return;
            if (j < levels) dense[j] = size;
            else far.emplace_back(price, size);
        };
        const auto old = [&](int price, float size) {
            if (size && !prior.contains(price)) add(price, size);
        };
        if (buy) for (const auto& [p,q] : extra) old(p,q);
        for (int i = 0; i < levels; ++i) {
            const int j = buy ? levels - 1 - i : i;
            old(close + sign*j, side[j]);
        }
        if (!buy) for (const auto& [p,q] : extra) old(p,q);
        const auto split = far.size();
        for (const auto& [p,q] : prior) add(p, static_cast<float>(q));
        if (far.size() != split) {
            std::sort(far.begin()+split, far.end());
            std::inplace_merge(far.begin(), far.begin()+split, far.end());
        }
    };
    restore(true, out.bid, out.bids, out.extra_bids);
    restore(false, out.ask, out.asks, out.extra_asks);
    return out;
}

void Market::validate(const Column& column) {
    if (column.eventSource != EventSource::None && column.eventSource != EventSource::Futu)
        throw std::invalid_argument("Unsupported event source");
    if (column.detailed()) {
        if (column.events.size() > Column::max_events || column.changes.size() > Column::max_changes)
            throw std::invalid_argument("Too many intraframe updates");
        auto checkQuote = [](int bid, int ask) {
            if (bid < 0 || ask < 0 || bid > 1000000000 || ask > 1000000000 || (ask && bid >= ask))
                throw std::invalid_argument("Invalid event quote");
        };
        checkQuote(column.openBid, column.openAsk);
        int time = -1, end = 0, trade = 0;
        for (const auto& e : column.events) {
            checkQuote(e.bid, e.ask);
            if (e.offsetNs < time || e.offsetNs >= 100000000 || e.offsetNs < 0 ||
                e.changeEnd < end || e.changeEnd > static_cast<int>(column.changes.size()) ||
                (e.tradeIndex != -1 && e.tradeIndex != trade))
                throw std::invalid_argument("Invalid event ordering");
            if (e.tradeIndex >= 0) ++trade;
            time = e.offsetNs;
            end = e.changeEnd;
        }
        if (end != static_cast<int>(column.changes.size()) || trade != static_cast<int>(column.trades.size()) ||
            column.bidAt(column.events.size()) != column.bid || column.askAt(column.events.size()) != column.ask)
            throw std::invalid_argument("Event stream does not match closing frame");
        for (const auto& d : column.changes)
            if (d.price <= 0 || d.price > 1000000000 || d.before < 0 || d.after < 0 ||
                d.before > 16777216 || d.after > 16777216)
                throw std::invalid_argument("Invalid depth change");
    } else if (!column.events.empty() || !column.changes.empty()) {
        throw std::invalid_argument("Missing event source");
    }
    auto invalid = [](float q) { return !std::isfinite(q) || q < 0 || q > 16777216 || std::floor(q) != q; };
    auto check_side = [&](int best, const auto& levels, const Column::Sparse& extra, int sign) {
        if (best < 0 || best > 1000000000 || (levels.front() == 0) != (best == 0) ||
            std::any_of(levels.begin(), levels.end(), invalid) || extra.size() > Column::max_extra ||
            (!best && (!extra.empty() || std::any_of(levels.begin(), levels.end(), [](float q) {return q != 0;}))))
            throw std::invalid_argument("Invalid side or quantity");
        int previous = 0;
        for (auto [price, quantity] : extra) {
            if (price <= previous || price > 1000000000 || (price - best) * sign < Column::levels ||
                quantity == 0 || invalid(quantity))
                throw std::invalid_argument("Invalid extended book");
            previous = price;
        }
    };
    check_side(column.bid, column.bids, column.extra_bids, -1);
    check_side(column.ask, column.asks, column.extra_asks, 1);
    if ((column.has_bid() && column.has_ask() && column.bid >= column.ask) ||
        (!column.has_bid() && !column.has_ask() && column.trades.empty() &&
         !(column.gap_center > 0 && column.gap_center <= 1000000000)))
        throw std::invalid_argument("Crossed or empty order book");
    if (column.trades.size() > Market::max_trades ||
        std::any_of(column.trades.begin(), column.trades.end(),
                    [](const Trade& trade) { return trade.size <= 0 || trade.price <= 0 || trade.price > 1000000000; })) {
        throw std::invalid_argument("Invalid trade batch");
    }
}

std::int64_t Market::first() const noexcept {
    return next_ - static_cast<std::int64_t>(history_.size());
}

const Column& Market::at(std::int64_t sequence) const {
    const auto start = first();
    if (sequence < start || sequence >= next_) throw std::out_of_range("Unknown column");
    return *history_[static_cast<std::size_t>(sequence - start)];
}

double Market::center_tick(std::int64_t sequence) const {
    return at(sequence).reference_tick();
}

void Market::set_heat_scale(float value) {
    if (!std::isfinite(value) || value < 1.f || value > 16777216.f)
        throw std::invalid_argument("Invalid heat scale");
    heat_scale_ = value;
}

float Market::volume(int price, bool buy) const noexcept {
    const auto entry = volume_.find(price);
    return entry == volume_.end() ? 0.0f : static_cast<float>(entry->second[buy]);
}

std::int64_t Market::session_volume(int price, bool buy) const noexcept {
    const auto entry = session_volume_.find(price);
    return entry == session_volume_.end() ? 0 : entry->second[buy];
}

void Market::session_profile_until(std::int64_t sequence, int low, std::span<PriceVolume> result) const {
    check_profile(first(), last(), sequence, low, result.size());
    if (result.empty()) return;

    for (std::size_t i = 0; i < result.size(); ++i) {
        const auto price = static_cast<int>(low + static_cast<std::int64_t>(i));
        const auto entry = session_volume_.find(price);
        result[i] = entry == session_volume_.end() ? PriceVolume{} : entry->second;
    }
    // Subtract the suffix in one pass. Older prints may have expired,
    // but every print after a retained column must still be accessible.
    visitTrades(sequence + 1, last(), [&](const Print& p) {
        const auto& trade = p.trade;
        if (trade.neutral) return;
        const auto offset = static_cast<std::int64_t>(trade.price) - low;
        if (offset >= 0 && static_cast<std::size_t>(offset) < result.size())
            result[static_cast<std::size_t>(offset)][trade.buy] -= trade.size;
    });
}

std::int64_t Market::session_neutral_volume(int price) const noexcept {
    const auto it = session_neutral_.find(price);
    return it == session_neutral_.end() ? 0 : it->second;
}

void Market::session_neutral_until(std::int64_t sequence, int low, std::span<std::int64_t> result) const {
    check_profile(first(), last(), sequence, low, result.size());
    if (result.empty()) return;
    std::fill(result.begin(), result.end(), 0);
    if (session_neutral_.empty()) return;
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = session_neutral_volume(static_cast<int>(low + static_cast<std::int64_t>(i)));
    visitTrades(sequence + 1, last(), [&](const Print& p) {
        const auto& trade = p.trade;
        if (!trade.neutral) return;
        const auto offset = static_cast<std::int64_t>(trade.price) - low;
        if (offset >= 0 && static_cast<std::size_t>(offset) < result.size())
            result[static_cast<std::size_t>(offset)] -= trade.size;
    });
}

void Market::append(Column column) {
    validate(column);
    if (column.timestamp_ms == -1)
        column.timestamp_ms = history_.empty() ? 0 : timestamp_ms(last()) + interval_ms;
    commit(std::make_shared<const Column>(std::move(column)));
}

const std::shared_ptr<const Column>& Market::latest_snapshot() const {
    if (history_.empty()) throw std::out_of_range("Empty market");
    return history_.back();
}

void Market::revise(std::shared_ptr<const Column> column) {
    if (history_.empty() || column->timestamp_ms != timestamp_ms(last()))
        throw std::invalid_argument("Can only revise the latest interval");
    // Retire the previous prefix from the live chart's time index as well as
    // the totals. commit() will repopulate the suffix from the replacement.
    if (!timeline_.empty()) {
        auto& block = timeline_.back();
        if (last() % blockSize == 0) {
            historyBytes_ -= block.bytes();
            timeline_.pop_back();
        } else {
            while (!block.quotes.empty() && block.quotes.back().frame == last()) block.quotes.pop_back();
            while (!block.prints.empty() && block.prints.back().frame == last()) block.prints.pop_back();
        }
    }
    // A replacement also undoes the original contribution to session totals.
    for (const auto& t : at(last()).trades) {
        if (t.neutral) session_neutral_[t.price] -= t.size;
        else session_volume_[t.price][t.buy] -= t.size;
    }
    removeRolling(*history_.back());
    history_.pop_back();
    --next_;
    commit(std::move(column));
}

void Market::removeRolling(const Column& column) {
    historyBytes_ -= snapshotBytes(column);
    for (const auto& trade : column.trades) {
        if (trade.neutral) continue;
        const auto it = volume_.find(trade.price);
        auto& totals = it->second;
        totals[trade.buy] -= trade.size;
        if (totals[0] == 0 && totals[1] == 0) volume_.erase(it);
    }
}

void Market::evictFirst() {
    removeRolling(*history_.front());
    history_.pop_front();
    if (!timeline_.empty() && first() % blockSize == 0) {
        historyBytes_ -= timeline_.front().bytes();
        timeline_.pop_front();
    }
}

void Market::trimHistory(std::size_t bytes) {
    while (history_.size() > 1 && historyBytes_ > bytes) evictFirst();
}

void Market::indexFrame(const Column& c) {
    if (timeline_.empty() || next_ % blockSize == 0) timeline_.emplace_back();
    auto& block = timeline_.back();
    const auto previousBytes = next_ % blockSize ? block.bytes() : 0;
    int bid = c.bidAt(0), ask = c.askAt(0);
    if (!history_.empty() && (history_.back()->bid != bid || history_.back()->ask != ask))
        block.quotes.push_back({next_, 0, bid, ask});
    for (const auto& e : c.events) {
        if (e.bid == bid && e.ask == ask) continue;
        bid = e.bid;
        ask = e.ask;
        block.quotes.push_back({next_, e.offsetNs, bid, ask});
    }
    framePrints(c, next_, [&](const Print& p) { block.prints.push_back(p); });
    historyBytes_ += block.bytes() - previousBytes;
}

void Market::commit(std::shared_ptr<const Column> column) {
    const auto stamp = column->timestamp_ms;
    if (stamp < 0 || stamp >= 253402300800000LL || stamp % interval_ms != 0 ||
        (!history_.empty() && stamp <= timestamp_ms(last())))
        throw std::invalid_argument("Timestamps must increase on a 100 ms boundary");
    if (maxColumns_ > capacity) indexFrame(*column);
    history_.push_back(std::move(column));
    ++next_;
    const auto& added = *history_.back();
    historyBytes_ += snapshotBytes(added);
    if (history_.size() > maxColumns_) evictFirst();
    for (const auto& trade : added.trades) {
        if (trade.neutral) {
            session_neutral_[trade.price] += trade.size;
            continue;
        }
        volume_[trade.price][trade.buy] += trade.size;
        session_volume_[trade.price][trade.buy] += trade.size;
    }
}

} // namespace bm
