#pragma once

#include "market.hpp"

#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>

namespace bm {

// Objects are movable. Use each instance from a single thread at a time.
// Errors throw std::exceptions with UTF-8 messages. No background work here.
class Replay {
public:
    Replay();
    ~Replay();
    Replay(Replay&&) noexcept;
    Replay& operator=(Replay&&) noexcept;
    // Failure or cancellation leaves the previously opened file and cursor intact.
    void open(const std::filesystem::path& path, std::stop_token stop = {});
    [[nodiscard]] std::int64_t size() const noexcept;
    [[nodiscard]] std::int64_t position() const noexcept;
    [[nodiscard]] const std::string& symbol() const noexcept;
    [[nodiscard]] const std::string& warning() const noexcept;
    [[nodiscard]] bool hasEvents() const noexcept;
    [[nodiscard]] std::int64_t timestamp_ms(std::int64_t index) const;
    // Seek reconstructs the retained chart window and cumulative session totals.
    void seek(Market& out, std::int64_t index);
    bool step(Market& out);
    bool read_next(Column& out);

private:
    struct State;
    std::unique_ptr<State> state_;
};

class Recorder {
public:
    Recorder();
    ~Recorder();
    Recorder(Recorder&&) noexcept;
    Recorder& operator=(Recorder&&) noexcept;
    void start(const std::filesystem::path& path, const std::string& symbol);
    // Auto-generated names must never replace an existing recording.
    void startNew(const std::filesystem::path& path, const std::string& symbol);
    void write(const Column& column);
    void stop();
    [[nodiscard]] bool active() const noexcept;

private:
    void open(const std::filesystem::path& path, const std::string& symbol, bool exclusive);
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace bm
