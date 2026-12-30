#pragma once

#include "session.hpp"

#include <deque>
#include <future>
#include <vector>

namespace bm {

// The UI thread owns every visible session. Closing a tab transfers the entire
// session to a background task that stops the feed and drains the recorder.
class Tabs {
public:
    explicit Tabs(bool persist = false);
    explicit Tabs(std::filesystem::path settingsFile);
    ~Tabs();
    Tabs(const Tabs&) = delete;
    Tabs& operator=(const Tabs&) = delete;
    static std::filesystem::path defaultPath();
    void restore();

    [[nodiscard]] int count() const noexcept { return static_cast<int>(tabs_.size()); }
    [[nodiscard]] int activeIndex() const noexcept { return active_; }
    Session& active() { return active_ < 0 ? blank_ : at(active_); }
    const Session& active() const { return active_ < 0 ? blank_ : at(active_); }
    Session& at(int index) { return *tabs_.at(static_cast<std::size_t>(index)); }
    const Session& at(int index) const { return *tabs_.at(static_cast<std::size_t>(index)); }
    void switchTo(int index);
    void close(int index);
    void connect(const std::wstring& code, unsigned short port);
    void openReplay(const std::filesystem::path& path, bool preview = false, ReplayWindow range = {});
    void record(const std::filesystem::path& path);
    // Empty disables automatic recording. In-progress manual files stay open.
    void setAutoRecord(const std::filesystem::path& directory);
    bool tick(double ms);
    void shutdown();
    [[nodiscard]] bool anySaving() const;
    [[nodiscard]] bool anyRecording(bool includeAutomatic = true) const;
    std::wstring takeError();

private:
    struct Retired {
        std::filesystem::path path;
        std::future<std::wstring> completion;
    };
    Session blank_{Source::Futu};
    std::vector<std::unique_ptr<Session>> tabs_;
    int active_ = -1;
    std::filesystem::path settings_;
    std::filesystem::path autoDirectory_;
    std::wstring lastLive_, errors_;
    std::deque<Session*> pending_;
    std::vector<Retired> retired_;
    bool restored_ = false;
    bool closing_ = false;
    void save();
    void activate(int index);
    void startPending(Session& session);
    void retire(std::unique_ptr<Session> session);
    void report(const std::wstring& message);
    void checkPath(const std::filesystem::path& path, bool writing) const;
};

} // namespace bm
