#pragma once

#include "market.hpp"

#include <cstdint>
#include <iosfwd>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace bm {

struct FutuSymbol {
    std::string symbol; // US.NVDA
    std::string name;   // UTF-8
    bool etf;
};

// Call on a background thread. Cancelling returns an empty list.
std::vector<FutuSymbol> fetchFutuSymbols(unsigned short port = 11111,
                                         std::stop_token cancel = {});

// OpenD 3003. The global usage deduplicates shared subscriptions, so adding
// per-connection usage can give a higher number. No identifiers are exported.
struct FutuQuota {
    int used = 0, remaining = 0;
    int own = 0, others = 0;
    int usBooks = 0, usTickers = 0, usBoth = 0, ownBoth = 0;
    [[nodiscard]] std::int64_t total() const { return std::int64_t(used) + remaining; }
};

[[nodiscard]] FutuQuota fetchFutuQuota(unsigned short port = 11111);

#ifdef BM_QUOTA_DIAGNOSTICS
namespace diagnostics {
// Manual probe only. Opens one dedicated local connection, waits for the
// minimum subscription lifetime, then releases its own requests and rechecks.
bool probeFutuQuota(unsigned short port, int batch, int chunk, bool extra,
                    int expectedExisting, std::ostream& progress);
}
#endif

enum class FutuState { Idle, Connecting, Waiting, Live, Error };

struct FutuStatus {
    FutuState state = FutuState::Idle;
    std::string message; // UTF-8. Never contains raw InitConnect data.
    std::uint64_t books = 0;
    std::uint64_t prints = 0;
    std::uint64_t neutral = 0;
    int bidLevels = 0;
    int askLevels = 0;
};

// One local, read-only OpenD connection. All network I/O is on the worker.
// Call start, stop, pop and status from the UI thread. Starting a new stream
// clears old columns. A stopped stream can be drained until pop returns false.
class FutuFeed {
public:
    FutuFeed();
    ~FutuFeed();
    FutuFeed(const FutuFeed&) = delete;
    FutuFeed& operator=(const FutuFeed&) = delete;

    void start(std::string symbol = "US.NVDA", unsigned short port = 11111);
    void stop();
    // Closed intervals are returned in order. Once caught up, the UI can
    // request the newest unpublished prefix (throughNs < durationNs). This
    // does not consume the final interval or enqueue every intermediate book.
    [[nodiscard]] bool pop(Column& out, bool includePreview = false);
    [[nodiscard]] FutuStatus status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bm
