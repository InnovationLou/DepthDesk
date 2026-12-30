#pragma once

#include "market.hpp"

#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>

namespace bm::recording {

inline bool isRecordingPath(const std::filesystem::path& path) {
    const auto ext = path.extension().native();
    return ext.size() == 4 && ext[0] == '.' &&
           (ext[1] == 'd' || ext[1] == 'D') && (ext[2] == 'd' || ext[2] == 'D') &&
           (ext[3] == 'r' || ext[3] == 'R');
}

// Single-symbol, append-only DDR files. Each completed block is independently
// readable, without a separate index or an end-of-file directory.
class Writer {
public:
    Writer();
    ~Writer();
    // Creates a new file. Existing recordings are always protected.
    void open(const std::filesystem::path& path, const std::string& symbol);
    void write(const Column& column);
    void close();

private:
    struct State;
    std::unique_ptr<State> state_;
};

class Reader {
public:
    Reader();
    ~Reader();
    void open(const std::filesystem::path& path, std::stop_token stop = {});
    [[nodiscard]] const std::string& symbol() const noexcept;
    [[nodiscard]] const std::string& warning() const noexcept;
    [[nodiscard]] EventSource source() const noexcept;
    [[nodiscard]] bool hasEvents() const noexcept;
    [[nodiscard]] std::int64_t size() const noexcept;
    [[nodiscard]] std::int64_t timestamp_ms(std::int64_t index) const;
    [[nodiscard]] Column read(std::int64_t index);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace bm::recording
