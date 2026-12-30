#include "tabs.hpp"
#include "symbols.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#include <utility>

namespace bm {
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

struct Preferences {
    unsigned short port = 11111;
    std::wstring active;
    std::vector<std::pair<std::wstring, unsigned short>> symbols;
};

unsigned short portNumber(std::string_view text) {
    unsigned int port{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), port);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || !port || port > 65535)
        throw std::runtime_error("订阅列表中的端口无效");
    return static_cast<unsigned short>(port);
}

Preferences readSettings(const fs::path& path) {
    Preferences prefs;
    if (!fs::exists(path)) return prefs;
    std::ifstream file(path);
    if (!file) throw std::runtime_error("无法读取订阅列表");
    std::string line;
    if (!std::getline(file, line) || line != "DepthDesk/1" ||
        !std::getline(file, line) || !line.starts_with("port="))
        throw std::runtime_error("订阅列表格式有误");
    prefs.port = portNumber(std::string_view(line).substr(5));
    if (!std::getline(file, line) || !line.starts_with("active="))
        throw std::runtime_error("缺少上次查看的标的");
    prefs.active = ticker(wide(std::string_view(line).substr(7)));
    std::unordered_set<std::wstring> seen;
    while (std::getline(file, line)) {
        const auto split = line.find(' ');
        if (split == std::string::npos) throw std::runtime_error("订阅列表缺少端口");
        auto code = ticker(wide(std::string_view(line).substr(0, split)));
        if (code.empty()) throw std::runtime_error("订阅列表中的股票代码无效");
        const auto port = portNumber(std::string_view(line).substr(split + 1));
        if (seen.insert(code).second) prefs.symbols.emplace_back(std::move(code), port);
    }
    if (!file.eof() || file.bad()) throw std::runtime_error("读取订阅列表失败");
    return prefs;
}

std::string ascii(const std::wstring& code) {
    std::string text;
    for (auto c : code) text += static_cast<char>(c);
    return text;
}

// Create the replacement on the same volume. Never truncate the last good
// settings file, even when a write fails or another instance is saving.
void replaceSettings(const fs::path& path, const std::string& data) {
    if (path.has_parent_path()) fs::create_directories(path.parent_path());
    static std::atomic<unsigned> serial{0};
    auto temp = path;
    temp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
            std::to_wstring(GetTickCount64()) + L"." + std::to_wstring(++serial) + L".tmp";
    HANDLE output = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE) throw std::runtime_error("无法创建订阅列表临时文件");
    DWORD written = 0;
    const bool ok = data.size() <= MAXDWORD &&
        WriteFile(output, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
        written == data.size() && FlushFileBuffers(output);
    const bool closed = CloseHandle(output) != FALSE;
    if (!ok || !closed || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp.c_str());
        throw std::runtime_error("无法更新订阅列表，请检查配置目录权限或磁盘空间");
    }
}

bool sameFile(const fs::path& first, const fs::path& second) {
    if (first.empty() || second.empty()) return false;
    std::error_code ec;
    if (fs::equivalent(first, second, ec)) return true;
    const auto a = fs::absolute(first).lexically_normal();
    const auto b = fs::absolute(second).lexically_normal();
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

std::wstring drain(std::unique_ptr<Session> session) {
    try {
        session->shutdown();
        while (session->saving) {
            session->tick(0);
            if (session->saving) std::this_thread::sleep_for(2ms);
        }
        return session->takeSaveError();
    } catch (const std::exception& e) {
        return session->symbol + L" · " + wide(e.what());
    }
}

} // namespace

fs::path Tabs::defaultPath() {
    constexpr auto name = L"LOCALAPPDATA";
    const auto size = GetEnvironmentVariableW(name, nullptr, 0);
    if (!size) return {};
    std::wstring folder(size, L'\0');
    const auto length = GetEnvironmentVariableW(name, folder.data(), size);
    if (!length || length >= size) return {};
    folder.resize(length);
    return fs::path(folder) / L"DepthDesk" / L"subscriptions.txt";
}

Tabs::Tabs(bool persist) : Tabs(persist ? defaultPath() : fs::path{}) {}
Tabs::Tabs(fs::path settingsFile) : settings_(std::move(settingsFile)) {}

Tabs::~Tabs() {
    // Explicit shutdown lets the window poll completions. The fallback also
    // covers a window creation failure, or an early exit during a recording.
    if (!closing_) {
        for (auto& s : tabs_) {
            try { s->shutdown(); } catch (...) {}
        }
    }
    // Async futures join on destruction. No recorder outlives its Session.
}

void Tabs::report(const std::wstring& message) {
    if (message.empty()) return;
    if (!errors_.empty()) errors_ += L"\n";
    errors_ += message;
}

std::wstring Tabs::takeError() { return std::exchange(errors_, {}); }

void Tabs::restore() {
    if (restored_ || closing_ || settings_.empty() || !tabs_.empty()) return;
    restored_ = true;
    try {
        const auto prefs = readSettings(settings_);
        blank_.port = prefs.port;
        int target = 0;
        for (const auto& [code, port] : prefs.symbols) {
            auto tab = std::make_unique<Session>(Source::Futu);
            tab->setAutoRecord(autoDirectory_);
            tab->symbol = tab->futuCode = code;
            tab->port = port;
            tab->notice = L"等待连接富途";
            if (code == prefs.active) target = count();
            tabs_.push_back(std::move(tab));
            pending_.push_back(tabs_.back().get());
        }
        if (!tabs_.empty()) activate(target);
    } catch (const std::exception& e) {
        report(wide(e.what()));
    }
}

void Tabs::save() {
    if (settings_.empty() || closing_) return;
    try {
        std::string data = "DepthDesk/1\nport=" + std::to_string(blank_.port) +
                           "\nactive=" + ascii(lastLive_) + "\n";
        for (const auto& tab : tabs_)
            if (tab->source == Source::Futu)
                data += ascii(tab->symbol) + ' ' + std::to_string(tab->port) + '\n';
        replaceSettings(settings_, data);
    } catch (const std::exception& e) {
        report(L"保存订阅列表失败 · " + wide(e.what()));
    }
}

void Tabs::startPending(Session& session) {
    if (!std::erase(pending_, &session)) return;
    try {
        session.connect(session.futuCode, session.port);
    } catch (const std::exception& e) {
        session.error = true;
        session.notice = wide(e.what());
    }
}

void Tabs::activate(int index) {
    if (active_ >= 0 && active_ != index) {
        auto& previous = active();
        previous.drag = Drag::None;
        previous.leaveHover();
        previous.move(-1, -1);
    }
    active_ = index;
    Session& current = active();
    if (active_ >= 0 && current.source == Source::Futu) {
        lastLive_ = current.symbol;
        blank_.port = current.port;
        startPending(current);
    }
    current.resetChart = true;
}

void Tabs::switchTo(int index) {
    if (index < 0 || index >= count() || index == active_ || closing_) return;
    activate(index);
    if (active().source == Source::Futu) save();
}

void Tabs::connect(const std::wstring& code, unsigned short port) {
    if (closing_) return;
    const auto valid = ticker(code);
    if (valid.empty() || port == 0) throw std::runtime_error("请检查美股代码和端口");
    for (int i = 0; i < count(); ++i) {
        auto& tab = at(i);
        if (tab.source != Source::Futu || tab.symbol != valid) continue;
        if (!tab.connected || tab.port != port) {
            std::erase(pending_, &tab);
            tab.connect(valid, port);
        }
        activate(i);
        save();
        return;
    }
    auto tab = std::make_unique<Session>(Source::Futu);
    tab->setAutoRecord(autoDirectory_);
    tab->connect(valid, port);
    tabs_.push_back(std::move(tab));
    activate(count() - 1);
    save();
}

void Tabs::checkPath(const fs::path& path, bool writing) const {
    if (path.empty()) throw std::runtime_error("请选择文件");
    if (writing && sameFile(path, settings_)) throw std::runtime_error("不能覆盖订阅列表");
    for (const auto& tab : tabs_) {
        if ((tab->recording || tab->saving) && sameFile(path, tab->recordingPath()))
            throw std::runtime_error("该文件仍在录制或保存，请选择其他文件");
        if (writing && sameFile(path, tab->replayPath()))
            throw std::runtime_error("不能覆盖正在回放的文件");
    }
    for (const auto& task : retired_)
        if (sameFile(path, task.path)) throw std::runtime_error("文件尚未保存完成");
}

void Tabs::openReplay(const fs::path& path, bool preview, ReplayWindow range) {
    if (closing_) return;
    checkPath(path, false);
    auto tab = std::make_unique<Session>(Source::Futu);
    tab->port = blank_.port;
    tab->openReplay(path, preview, range);
    tabs_.push_back(std::move(tab));
    activate(count() - 1);
}

void Tabs::record(const fs::path& path) {
    if (closing_) return;
    checkPath(path, true);
    active().record(path);
}

void Tabs::setAutoRecord(const fs::path& directory) {
    if (closing_) return;
    if (!directory.empty() && !directory.is_absolute())
        throw std::runtime_error("自动录制需要完整的目录路径");
    autoDirectory_ = directory;
    blank_.setAutoRecord(directory);
    for (auto& tab : tabs_) tab->setAutoRecord(directory);
}

void Tabs::retire(std::unique_ptr<Session> session) {
    if (!session->connected && !session->saving && !session->recording && session->source != Source::Replay) {
        report(session->takeSaveError());
        return;
    }
    const auto path = (session->recording || session->saving) ? session->recordingPath() : fs::path{};
    // Retain ownership if the system cannot launch another worker.
    auto owned = std::make_shared<std::unique_ptr<Session>>(std::move(session));
    try {
        retired_.push_back({path, std::async(std::launch::async, [owned] {
            return drain(std::move(*owned));
        })});
    } catch (const std::system_error&) {
        report(drain(std::move(*owned)));
    }
}

void Tabs::close(int index) {
    if (closing_ || index < 0 || index >= count()) return;
    auto removed = std::move(tabs_[index]);
    std::erase(pending_, removed.get());
    tabs_.erase(tabs_.begin() + index);
    const bool live = removed->source == Source::Futu;
    const bool removedActive = index == active_;
    if (removedActive) {
        active_ = -1;
        activate(std::min(index, count() - 1));
    } else if (index < active_) --active_;
    if (live && lastLive_ == removed->symbol) {
        lastLive_.clear();
        for (const auto& tab : tabs_) {
            if (tab->source != Source::Futu) continue;
            lastLive_ = tab->symbol;
            blank_.port = tab->port;
            break;
        }
    }
    if (live || (removedActive && active_ >= 0 && active().source == Source::Futu)) save();
    retire(std::move(removed));
}

bool Tabs::tick(double ms) {
    bool dirty = false;
    // Network work is asynchronous. Stagger restored connections to avoid
    // launching every worker at once before the first paint.
    if (!pending_.empty()) {
        startPending(*pending_.front());
        dirty = true;
    }
    const auto* foreground = &active();
    // Share a soft snapshot budget across live symbols. A new subscription
    // need not displace history until the combined data actually needs space.
    constexpr std::size_t liveBudget = 2ULL * 1024 * 1024 * 1024;
    std::size_t liveBytes = 0;
    Session* largest = nullptr;
    for (auto& tab : tabs_) {
        try {
            if (tab->tick(ms, tab.get() == foreground)) dirty = true;
        } catch (const std::exception& e) {
            tab->error = true;
            tab->notice = wide(e.what());
            dirty = true;
        }
        report(tab->takeSaveError());
        if (tab->source == Source::Futu) {
            liveBytes += tab->market.historyBytes();
            if (!largest || tab->market.historyBytes() > largest->market.historyBytes())
                largest = tab.get();
        }
    }
    if (largest && liveBytes > liveBudget) {
        const auto used = largest->market.historyBytes();
        largest->market.trimHistory(used - std::min(used, liveBytes - liveBudget));
        largest->onData();
        if (largest == foreground) dirty = true;
    }
    for (auto it = retired_.begin(); it != retired_.end();) {
        if (it->completion.wait_for(0ms) != std::future_status::ready) {
            ++it;
            continue;
        }
        try { report(it->completion.get()); }
        catch (const std::exception& e) { report(wide(e.what())); }
        it = retired_.erase(it);
        dirty = true;
    }
    return dirty;
}

bool Tabs::anySaving() const {
    return !retired_.empty() || std::any_of(tabs_.begin(), tabs_.end(), [](const auto& tab) {
        return tab->saving;
    });
}

bool Tabs::anyRecording(bool includeAutomatic) const {
    return std::any_of(tabs_.begin(), tabs_.end(), [includeAutomatic](const auto& tab) {
        return tab->recording && (includeAutomatic || !tab->automaticRecording());
    });
}

void Tabs::shutdown() {
    if (closing_) return;
    closing_ = true;
    pending_.clear();
    // Unlike closing a tab, exiting must preserve the saved live list.
    for (auto& tab : tabs_) retire(std::move(tab));
    tabs_.clear();
    active_ = -1;
    blank_.notice = L"正在关闭行情并保存录制文件";
    blank_.resetChart = true;
}

} // namespace bm
