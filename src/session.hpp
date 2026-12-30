#pragma once

#include "workspace.hpp"
#include "futu.hpp"
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace bm {

inline std::wstring wide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const auto count = static_cast<int>(utf8.size());
    const int length = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), count, nullptr, 0);
    std::wstring result(length, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), count, result.data(), length);
    return result;
}

struct ReplayWindow {
    int first = 0, last = -1;
    int focusNs = -1;
    bool enabled() const { return last >= first; }
};

class Session : public Workspace {
    struct Files;
    std::unique_ptr<Files> files_;
    FutuFeed feed_;
    double elapsed_ = 0;
    bool stepPending_ = false;
    std::shared_ptr<const Column> currentFull_;
    bool playEvents(double ms);
    int openingSpan_ = 1100;
    int focusNs_ = -1;
    int seekThrough_ = -1;
    int seekEvents_ = -1;
    bool resumeVisible(bool step);
    void showEventPrefix(int count);
    bool saveFailureReported_ = false;
    std::int64_t recordCount_ = 0;
    std::filesystem::path autoDirectory_;
    bool autoPending_ = false;
    bool automatic_ = false;
    std::string lastFeedMessage_;
    void change(Source next);
    void publish(std::shared_ptr<const Column> column);
    bool drainFeed(int limit, bool includePreview = true);
    bool livePreview() const;
    void capture(std::shared_ptr<const Column> column);
    void beginRecording(const std::filesystem::path& path, bool automatic);
    void startPendingRecording();
    void finishWriter();
    bool play(double ms);
public:
    explicit Session(Source initial = Source::Futu);
    ~Session();
    std::wstring symbol, futuCode;
    unsigned short port = 11111;
    bool connected = false;
    bool loading = false;
    bool recording = false;
    bool saving = false;
    bool saveFailed = false;
    bool resetChart = false;
    bool error = false;
    std::wstring notice;
    std::wstring recordMessage;
    std::wstring fileName;
    std::int64_t total = 0;
    double rate = 1;
    double seekFraction = 0;

    bool tick(double ms, bool visible = true);
    bool canRecord() const;
    bool enabled(Action id) const;
    void connect(const std::wstring& code, unsigned short portNumber);
    void disconnect();
    void record(const std::filesystem::path& path);
    void setAutoRecord(const std::filesystem::path& directory);
    [[nodiscard]] bool autoRecordEnabled() const { return source == Source::Futu && !autoDirectory_.empty(); }
    [[nodiscard]] bool automaticRecording() const { return recording && automatic_; }
    [[nodiscard]] const std::filesystem::path& recordingPath() const;
    [[nodiscard]] const std::filesystem::path& replayPath() const;
    [[nodiscard]] std::wstring takeSaveError();
    void stopRecording();
    void openReplay(const std::filesystem::path& path, bool preview = false, ReplayWindow range = {});
    void seekTo(std::int64_t index, bool resume = false);
    void playPause();
    void singleStep();
    void previousEvent();
    bool finished() const { return total > 0 && market.last() + 1 == total && !currentFull_; }
    void shutdown();
    static bool selfTest();
};

} // namespace bm
