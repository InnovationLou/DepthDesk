#include "session.hpp"
#include "replay.hpp"
#include "symbols.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cwchar>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <stdexcept>
#include <vector>

namespace bm {
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
using Snapshot = std::shared_ptr<const Column>;
constexpr int findPreviousEvent = -2;

// Return the nearest nonempty interval, or the index just before this
// retained history. The reader can then fetch the preceding window.
std::int64_t priorActiveFrame(const Market& market, std::int64_t frame) {
    while (frame >= market.first() && market.at(frame).events.empty()) --frame;
    return frame;
}

std::string feedName(const std::wstring& code) {
    std::string result = "US.";
    for (auto c : code) result.push_back(static_cast<char>(c));
    return result;
}

fs::path autoFile(const fs::path& directory, const std::wstring& code) {
    static std::atomic<unsigned> serial{0};
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t suffix[96]{};
    swprintf_s(suffix, L"-AUTO-%04u%02u%02u-%02u%02u%02u-%03u-%lu-%u.ddr",
               now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
               now.wMilliseconds, GetCurrentProcessId(), ++serial);
    return directory / (L"FUTU-" + code + suffix);
}

// Single owner of Replay. Position changes retire both the old history and the
// prefetch queue together. An obsolete open/seek cannot publish into a new session.
class Reader {
public:
    static constexpr std::size_t capacity = 128;
    struct Loaded {
        Market market;
        std::wstring symbol, warning;
        std::int64_t total = 0;
    };
    std::mutex mutex;
    std::condition_variable cv;
    std::unique_ptr<Loaded> ready;
    std::deque<Snapshot> queue;
    std::wstring failure;

    void request(const fs::path& path, std::int64_t position) {
        std::unique_ptr<Loaded> oldModel;
        std::deque<Snapshot> pending;
        std::unique_lock lock(mutex);
        cancel_.request_stop();
        cancel_ = std::stop_source{};
        requestPath_ = path;
        target_ = position;
        ++epoch_;
        oldModel.swap(ready);
        pending.swap(queue);
        failure.clear();
        if (!thread_.joinable() && !path.empty()) thread_ = std::thread([this]{ run(); });
        lock.unlock();
        cv.notify_one();
    }
    ~Reader() {
        {
            std::lock_guard lock(mutex);
            quit_ = true;
            cancel_.request_stop();
        }
        cv.notify_one();
        if (thread_.joinable()) thread_.join();
    }
private:
    fs::path requestPath_;
    std::int64_t target_ = 0;
    std::uint64_t epoch_ = 0;
    bool quit_ = false;
    std::stop_source cancel_;
    std::thread thread_;

    void run() {
        Replay replay;
        bool reading = false;
        std::uint64_t epoch = 0;
        for (;;) {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] {return quit_ || epoch_ != epoch || (reading && queue.size() < capacity);});
            if (quit_) return;
            const bool reset = epoch_ != epoch;
            epoch = epoch_;
            const auto stop = cancel_.get_token();
            const auto index = target_;
            auto file = reset ? requestPath_ : fs::path{};
            const auto available = capacity - queue.size();
            lock.unlock();
            try {
                if (reset) {
                    reading = false;
                    if (index < -1) { replay = Replay{}; continue; }
                    if (!file.empty()) replay.open(file, stop);
                    if (stop.stop_requested()) continue;
                    auto model = std::make_unique<Loaded>();
                    model->total = replay.size();
                    if (model->total <= 0) throw std::runtime_error("回放文件没有行情数据");
                    replay.seek(model->market, index < 0 ? model->total - 1 : index);
                    model->symbol = wide(replay.symbol());
                    model->warning = wide(replay.warning());
                    reading = replay.position() + 1 < model->total;
                    lock.lock();
                    if (epoch == epoch_) ready = std::move(model);
                } else {
                    // One producer. During I/O the consumer can only free more
                    // space, and a seek invalidates the entire batch by epoch.
                    std::array<Snapshot, 16> batch;
                    const auto count = std::min(available, batch.size());
                    std::size_t used = 0;
                    while (used < count && !stop.stop_requested()) {
                        Column column;
                        if (!replay.read_next(column)) { reading = false; break; }
                        batch[used++] = std::make_shared<const Column>(std::move(column));
                    }
                    lock.lock();
                    if (epoch == epoch_) {
                        for (std::size_t i = 0; i < used; ++i)
                            queue.push_back(std::move(batch[i]));
                    }
                    lock.unlock();
                }
            } catch (const std::exception& e) {
                if (!lock.owns_lock()) lock.lock();
                reading = false;
                if (epoch == epoch_) failure = wide(e.what());
            }
        }
    }
};

// File writes and final flush never block paint/input. A slow disk is
// reported before losing a frame, and queued frames are flushed on exit.
class Writer {
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Snapshot> queue_;
    std::atomic<std::size_t> pending_ = 0;
    bool closed_ = false;
    std::future<void> result_;
public:
    ~Writer() {
        finish();
        if (result_.valid()) result_.wait();
    }
    void begin(fs::path file, std::string symbol, bool automatic, std::vector<Snapshot> cached) {
        queue_.clear();
        pending_ = 0;
        closed_ = false;
        result_ = std::async(std::launch::async, [this, file, symbol, automatic, cached = std::move(cached)]() mutable {
            Recorder sink;
            if (automatic) {
                std::error_code ec;
                fs::create_directories(file.parent_path(), ec);
                if (ec) throw std::runtime_error("无法创建自动录制目录，请检查目录设置和写入权限");
            }
            // Both manual and automatic recordings use exclusive create.
            sink.startNew(file, symbol);
            // Pinned history predates every item in the live queue and
            // does not consume its 1024 slots. Release each frame as written.
            for (auto& column : cached) {
                sink.write(*column);
                column.reset();
            }
            std::vector<Snapshot>().swap(cached);
            std::deque<Snapshot> batch;
            for (;;) {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [&]{ return closed_ || !queue_.empty(); });
                if (queue_.empty()) break;
                batch.swap(queue_);
                lock.unlock();
                for (const auto& column : batch) {
                    // Keep the original 1024-frame limit across both queues.
                    pending_.fetch_sub(1, std::memory_order_relaxed);
                    sink.write(*column);
                }
                batch.clear();
            }
            sink.stop();
        });
    }
    void push(const Snapshot& column) {
        std::unique_lock lock(mutex_);
        if (pending_.load(std::memory_order_relaxed) >= 1024)
            throw std::runtime_error("磁盘写入过慢，已停止录制");
        const bool wake = queue_.empty();
        queue_.push_back(column);
        pending_.fetch_add(1, std::memory_order_relaxed);
        lock.unlock();
        if (wake) cv_.notify_one();
    }
    void finish() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        cv_.notify_one();
    }
    bool completed() {
        if (!result_.valid() || result_.wait_for(0ms) != std::future_status::ready) return false;
        result_.get();
        return true;
    }
};
} // namespace

struct Session::Files {
    Reader reader;
    Writer writer;
    fs::path recorded;
    fs::path replayFile;
};

Session::Session(Source initial) : Workspace(initial), files_(std::make_unique<Files>()) {}
Session::~Session() = default;

const fs::path& Session::recordingPath() const { return files_->recorded; }
const fs::path& Session::replayPath() const { return files_->replayFile; }

std::wstring Session::takeSaveError() {
    // Keep the status visible in the tab after its one notification is queued.
    if (!saveFailed || saveFailureReported_) return {};
    saveFailureReported_ = true;
    return symbol + L" · " + recordMessage;
}

void Session::change(Source next) {
    if (recording) throw std::runtime_error("请先停止录制并保存");
    if (connected) feed_.stop();
    if (source == Source::Replay) files_->reader.request({}, -2);
    source = next;
    autoPending_ = autoRecordEnabled();
    currentFull_.reset();
    seekThrough_ = seekEvents_ = -1;
    connected = loading = error = paused = stepPending_ = false;
    if (!saving) { recordMessage.clear(); saveFailed = false; }
    notice.clear();
    lastFeedMessage_.clear();
    fileName.clear();
    files_->replayFile.clear();
    total = 0;
    rate = 1;
    elapsed_ = 0;
    undo.clear();
    redo.clear();
    inspecting = false;
    view.hoverCycle = 0;
    view.crosshair = false;
    follow = true;
    market = newMarket(source);
    latest(true);
    resetChart = true;
}

void Session::connect(const std::wstring& code, unsigned short portNumber) {
    const auto valid = ticker(code);
    if (valid.empty() || portNumber == 0) throw std::runtime_error("请检查股票代码和端口");
    change(Source::Futu);
    symbol = futuCode = valid;
    port = portNumber;
    notice = L"正在连接富途 127.0.0.1:" + std::to_wstring(port);
    feed_.start(feedName(valid), port);
    connected = true;
}

void Session::publish(Snapshot column) {
    const bool first = !hasData();
    // Each live prefix replaces its predecessor, including when the worker
    // seals the interval. Only that final version may enter the writer.
    if (livePreview()) market.revise(std::move(column));
    else market.commit(std::move(column));
    if (first) latest(false);
    if (recording && !livePreview()) capture(market.latest_snapshot());
    else if (autoPending_ && connected && (!saveFailed || saveFailureReported_)) startPendingRecording();
    onData();
}

bool Session::livePreview() const {
    return source == Source::Futu && hasData() && market.latest_snapshot()->throughNs < Column::durationNs;
}

bool Session::drainFeed(int limit, bool includePreview) {
    Column column;
    int count = 0;
    while ((limit < 0 || count < limit) && feed_.pop(column, includePreview)) {
        publish(std::make_shared<const Column>(std::move(column)));
        ++count;
        if (livePreview()) break;
    }
    return count != 0;
}

void Session::capture(Snapshot column) {
    if (!recording) return;
    try {
        files_->writer.push(column);
        ++recordCount_;
    } catch (const std::exception& e) {
        finishWriter();
        saveFailed = true;
        recordMessage = wide(e.what());
    }
}

void Session::disconnect() {
    if (connected) {
        feed_.stop();
        connected = false;
        drainFeed(-1);
    }
    if (autoPending_) startPendingRecording();
    stopRecording();
    paused = true;
    notice = L"富途已断开";
    if (hasData()) notice += L" · 保留最后行情";
}

bool Session::canRecord() const {
    return !saving && hasData() && source == Source::Futu && connected;
}

bool Session::enabled(Action id) const {
    const auto playable = [this] { return total > 1 || (total == 1 && eventData()); };
    switch (id) {
    case OneStep: case Speed: case Seek:
        return source == Source::Replay && !loading && !error && playable();
    case Record: return recording || canRecord();
    case AutoRecord: return source == Source::Futu;
    case Pause: return hasData() && !loading && (source != Source::Futu || connected) &&
                       (source != Source::Replay || (!error && playable()));
    case Latest: case PriceMode: case ZoomIn: case ZoomOut: return hasData() && !loading;
    default: return true;
    }
}

void Session::record(const fs::path& path) {
    if (recording || !canRecord()) throw std::runtime_error("当前无可录制的行情");
    beginRecording(path, false);
}

void Session::beginRecording(const fs::path& path, bool automatic) {
    // Pin only completed intervals. A displayed live prefix will be submitted
    // exactly once when the producer closes it or the recording is stopped.
    std::vector<Snapshot> cached;
    if (automatic) cached.assign(market.history_.begin(), market.history_.end() - int(livePreview()));
    files_->recorded = path;
    const auto count = static_cast<std::int64_t>(cached.size());
    files_->writer.begin(path, feedName(symbol), automatic, std::move(cached));
    automatic_ = automatic;
    autoPending_ = false;
    recording = true;
    saveFailureReported_ = false;
    saveFailed = false;
    recordMessage.clear();
    recordCount_ = count;
    if (!automatic && !livePreview()) capture(market.latest_snapshot());
}

void Session::setAutoRecord(const fs::path& directory) {
    if (source != Source::Futu || directory == autoDirectory_) return;
    const bool enabledBefore = autoRecordEnabled();
    autoDirectory_ = directory;
    if (!autoRecordEnabled()) {
        autoPending_ = false;
        if (automaticRecording()) stopRecording();
    } else if (!recording && (!enabledBefore || saveFailed)) {
        autoPending_ = true;
        startPendingRecording();
    }
}

void Session::startPendingRecording() {
    if (!autoPending_ || !hasData() || recording || saving) return;
    // One attempt per connection or switch-on. A failed disk or an explicit
    // stop must not cause a new file (and error dialog) on every quote.
    autoPending_ = false;
    try {
        beginRecording(autoFile(autoDirectory_, symbol), true);
        if (!connected) finishWriter();
    } catch (const std::exception& e) {
        saveFailureReported_ = false;
        saveFailed = true;
        recordMessage = L"自动录制失败 · " + wide(e.what());
    }
}

void Session::stopRecording() {
    if (!recording) return;
    // Capture up to the stop request even between UI refreshes. Seal a private
    // copy so later pushes can still extend the live view in the same interval.
    if (connected) drainFeed(-1);
    if (recording && livePreview()) {
        auto final = std::make_shared<Column>(*market.latest_snapshot());
        final->throughNs = Column::durationNs;
        capture(std::move(final));
    }
    finishWriter();
}

void Session::finishWriter() {
    if (!recording) return;
    recording = false;
    saving = true;
    files_->writer.finish();
}

void Session::openReplay(const fs::path& path, bool preview, ReplayWindow range) {
    if (path.empty()) throw std::runtime_error("请选择回放文件");
    if (saving && path == files_->recorded) throw std::runtime_error("录制文件尚未保存完成");
    change(Source::Replay);
    files_->replayFile = path;
    fileName = path.filename().wstring();
    symbol = L"—";
    loading = true;
    paused = preview || range.enabled();
    openingSpan_ = range.enabled() ? range.last - range.first + 1 : 1100;
    focusNs_ = range.focusNs;
    view.individual = range.enabled();
    notice = L"正在读取 " + fileName;
    files_->reader.request(path, range.enabled() ? range.last : preview ? -1 : 0);
}

void Session::seekTo(std::int64_t index, bool resume) {
    if (!enabled(Seek)) return;
    paused = !resume;
    stepPending_ = false;
    seekThrough_ = seekEvents_ = -1;
    loading = true;
    const auto target = std::clamp<std::int64_t>(index, 0, total - 1);
    seekFraction = static_cast<double>(target) / std::max<std::int64_t>(1, total - 1);
    notice = L"正在定位…";
    files_->reader.request({}, target);
}

// A zoomed or panned view can end halfway through an earlier checkpoint.
// Rebuild the session totals there before consuming the very next event.
bool Session::resumeVisible(bool step) {
    if (source != Source::Replay || follow || !eventData() || view.right >= market.head()) return false;
    const auto index = static_cast<std::int64_t>(std::ceil(view.right));
    const int through = static_cast<int>(std::llround((view.right + 1. - index) * Column::durationNs));
    seekTo(index, !step);
    seekThrough_ = std::clamp(through, 0, Column::durationNs);
    stepPending_ = step;
    return true;
}

void Session::playPause() {
    if (!enabled(Pause)) return;
    if (paused && resumeVisible(false)) return;
    if (source == Source::Replay && finished()) { seekTo(0, true); return; }
    paused = !paused;
    elapsed_ = 0;
    stepPending_ = false;
    if (!paused && (source == Source::Futu || !follow)) latest(false);
}

void Session::singleStep() {
    if (!enabled(OneStep)) return;
    if (resumeVisible(true)) return;
    if (finished()) {
        seekTo(0);
        if (eventData()) { seekThrough_ = 0; stepPending_ = true; }
        return;
    }
    paused = true;
    stepPending_ = true;
    elapsed_ = 0;
    play(0);
}

void Session::showEventPrefix(int count) {
    if (!currentFull_) currentFull_ = market.latest_snapshot();
    const auto& full = *currentFull_;
    const int through = count ? full.events.at(count - 1).offsetNs + 1 : 1;
    market.revise(std::make_shared<const Column>(full.prefix(count, through)));
    if (through == Column::durationNs && count == static_cast<int>(full.events.size()))
        currentFull_.reset();
}

void Session::previousEvent() {
    if (!enabled(OneStep)) return;
    paused = true;
    stepPending_ = false;
    elapsed_ = 0;
    const bool detached = !follow && view.right < market.head();
    auto frame = detached ? static_cast<std::int64_t>(std::ceil(view.right)) : market.last();
    if (!eventData()) {
        seekTo(frame - 1);
        return;
    }
    // A prefix length, unlike a timestamp, distinguishes simultaneous pushes.
    const auto& shown = market.at(frame);
    const auto visible = detached ? shown.before(view.right + 1. - frame) : shown.events.size();
    int count = std::max(0, static_cast<int>(visible) - 1);
    if (!count && frame > 0) {
        frame = priorActiveFrame(market, frame - 1);
        if (frame >= market.first()) count = static_cast<int>(market.at(frame).events.size());
        else if (frame >= 0) count = findPreviousEvent;
        else frame = 0;
    }
    if (frame != market.last()) {
        seekTo(frame);
        seekEvents_ = count;
        return;
    }
    showEventPrefix(count);
    latest(false);
}

bool Session::playEvents(double ms) {
    auto& reader = files_->reader;
    if (stepPending_ && !follow) latest(false);
    // The reader prefetches complete 100 ms checkpoints. Publish only the
    // prefix at the playback clock, even when several events share a timestamp.
    double budget = std::min(2000., elapsed_ + ms * rate);
    elapsed_ = 0;
    bool dirty = false;
    for (int iter = 0; iter < 64 && (stepPending_ || budget > 0); ++iter) {
        const bool replacing = bool(currentFull_);
        if (!replacing) {
            std::unique_lock lock(reader.mutex);
            if (reader.queue.empty()) break;
            currentFull_ = std::move(reader.queue.front());
            reader.queue.pop_front();
            lock.unlock();
            reader.cv.notify_one();
        }
        const auto& full = *currentFull_;
        const auto& prior = market.at(market.last());
        const int previous = replacing ? prior.throughNs : 0;
        const std::size_t seen = replacing ? prior.events.size() : 0;
        const auto time = previous + static_cast<std::int64_t>(std::round(budget * 1e6));
        const bool next = stepPending_ && seen < full.events.size();
        const int through = next ? full.events[seen].offsetNs + 1 :
            stepPending_ ? Column::durationNs : static_cast<int>(std::clamp<std::int64_t>(time,1,Column::durationNs));
        const auto n = next ? seen + 1 : full.eventCount(through - 1);
        const bool complete = through == Column::durationNs && n == full.events.size();
        Snapshot now = complete ? currentFull_ : std::make_shared<const Column>(full.prefix(n, through));
        if (replacing) {
            market.revise(std::move(now));
            onData();
        } else publish(std::move(now));
        if (complete) currentFull_.reset();
        dirty = true;
        budget = stepPending_ ? 0 : std::max(0., budget - (through - previous) / 1e6);
        if (next || finished()) {
            stepPending_ = false;
            if (finished()) paused = true;
            return true;
        }
        if (!complete) return true;
    }
    elapsed_ = budget;
    return dirty;
}

bool Session::play(double ms) {
    auto& reader = files_->reader;
    std::unique_lock lock(reader.mutex);
    if (!reader.failure.empty()) {
        notice = std::move(reader.failure);
        reader.failure.clear();
        loading = false;
        paused = error = true;
        return true;
    }
    if (loading) {
        if (!reader.ready) return false;
        auto model = std::move(reader.ready);
        lock.unlock();
        if (seekEvents_ == findPreviousEvent) {
            const auto& window = model->market;
            const auto frame = priorActiveFrame(window, window.last());
            if (frame >= window.first()) seekEvents_ = static_cast<int>(window.at(frame).events.size());
            else if (frame < 0) seekEvents_ = 0;
            // Keep the old view until the chosen checkpoint and its session
            // totals are ready, even across a long gap with no pushes.
            const auto target = std::max<std::int64_t>(frame, 0);
            if (target != window.last()) {
                reader.request({}, target);
                return false;
            }
        }
        const bool initial = total == 0;
        market = std::move(model->market);
        currentFull_.reset();
        if (seekThrough_ < 0 && !paused && market.last() == 0) seekThrough_ = 0;
        if (eventData() && seekEvents_ >= 0) {
            showEventPrefix(seekEvents_);
        } else if (eventData() && seekThrough_ >= 0 && seekThrough_ < Column::durationNs) {
            currentFull_ = market.latest_snapshot();
            const auto n = currentFull_->eventCount(seekThrough_ - 1);
            market.revise(std::make_shared<const Column>(currentFull_->prefix(n, std::max(1, seekThrough_))));
        }
        seekThrough_ = seekEvents_ = -1;
        symbol = std::move(model->symbol);
        if (symbol.starts_with(L"US.")) symbol.erase(0, 3);
        total = model->total;
        notice = std::move(model->warning);
        loading = false;
        elapsed_ = 0;
        if (finished()) paused = true;
        undo.clear();
        redo.clear();
        latest(initial);
        if (initial && total > 1)
            view.step = std::clamp(width() / std::min<std::int64_t>(total, openingSpan_), minStep(), maxStep());
        if (initial && focusNs_ >= 0 && eventData())
            focusEvent(double(market.last()) + focusNs_/1.e8);
        resetChart = true;
        return true;
    }
    if (error || (paused && !stepPending_) || drag == Drag::Seek) return false;
    if (hasData() && market.at(market.last()).detailed()) {
        lock.unlock();
        return playEvents(ms);
    }
    constexpr int maxElapsed = 2000;
    elapsed_ = std::clamp(elapsed_ + ms * rate, 0., double(maxElapsed));
    const auto due = stepPending_ ? 1u : static_cast<unsigned>(elapsed_ / Market::interval_ms);
    const auto count = std::min<std::size_t>(due, reader.queue.size());
    if (!count) return false;
    const bool wake = reader.queue.size() == Reader::capacity;
    std::array<Snapshot, maxElapsed / Market::interval_ms> batch;
    for (std::size_t i = 0; i < count; ++i) {
        batch[i] = std::move(reader.queue.front());
        reader.queue.pop_front();
    }
    lock.unlock();
    if (wake) reader.cv.notify_one();
    if (stepPending_ && !follow) latest(false);
    for (std::size_t i = 0; i < count; ++i) publish(std::move(batch[i]));
    if (market.last() + 1 == total) paused = true;
    if (stepPending_) stepPending_ = false;
    else elapsed_ -= static_cast<double>(count * Market::interval_ms);
    return true;
}

bool Session::tick(double ms, bool visible) {
    bool dirty = false;
    if (recording || saving) {
        try {
            if (files_->writer.completed()) {
                recording = saving = false;
                if (!saveFailed)
                    recordMessage = L"已保存 " + std::to_wstring(recordCount_) + L" 帧 · " +
                                    files_->recorded.filename().wstring();
                dirty = true;
            }
        } catch (const std::exception& e) {
            recording = saving = false;
            saveFailed = true;
            recordMessage = L"保存失败 · " + wide(e.what());
            dirty = true;
        }
    }
    // Hidden tabs keep advancing and recording. Only changes visible in their
    // tab strip (status, symbol, first quote or error) require a repaint.
    if (source == Source::Replay) {
        const bool wasLoading = loading;
        const bool changed = play(ms);
        return dirty || (changed && (visible || wasLoading || error));
    }
    // A reconnect or quick re-enable may have received data while the
    // previous file was still flushing. Its own history starts at frame zero.
    if (autoPending_ && !saving && hasData() && (!saveFailed || saveFailureReported_)) {
        startPendingRecording();
        dirty = true;
    }
    if (!connected) return dirty;
    const bool first = !hasData();
    const bool wasRecording = recording;
    if (drainFeed(128, visible || first) && (visible || first || recording != wasRecording)) dirty = true;
    auto status = feed_.status();
    if (status.state == FutuState::Error || status.state == FutuState::Idle) {
        disconnect();
        error = true;
        notice = status.message.empty() ? L"富途行情连接已关闭" : wide(status.message);
        return true;
    }
    if (status.message != lastFeedMessage_) {
        notice = wide(status.message);
        lastFeedMessage_ = std::move(status.message);
        if (visible) dirty = true;
    }
    return dirty;
}

void Session::shutdown() {
    if (connected) disconnect();
    stopRecording();
    paused = true;
}

bool Session::selfTest() {
    const auto dir = fs::temp_directory_path() / (L"DepthDesk-session-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(dir)) return false;
    const auto name = dir / "nvda.ddr", second = dir / "aapl.ddr";
    struct Cleanup {
        fs::path dir;
        ~Cleanup() {
            std::error_code ec;
            fs::remove(dir / "nvda.ddr", ec);
            fs::remove(dir / "aapl.ddr", ec);
            fs::remove(dir, ec);
        }
    } cleanup{dir};
    Session s;
    s.symbol = L"NVDA";
    Column c;
    c.bid = 14000; c.ask = 14001; c.bids[0] = 100; c.asks[0] = 80;
    c.timestamp_ms = 1767605400000LL;
    auto send = [&] {
        Market::validate(c);
        s.publish(std::make_shared<const Column>(c));
    };
    send();
    s.connected = true;
    s.layout.update(D2D1::SizeF(1440, 902), s.view);
    auto wait = [&](auto ready) {
        for (int i = 0; i < 1000; ++i) {
            s.tick(0);
            if (s.error) throw std::runtime_error("Unexpected session error");
            if (ready()) return true;
            std::this_thread::sleep_for(2ms);
        }
        return false;
    };
    auto first = s.market.timestamp_ms(s.market.last());
    s.record(name);
    bool blocked = false;
    try { s.change(Source::Replay); }
    catch (const std::runtime_error&) { blocked = true; }
    if (!blocked || s.source != Source::Futu || !s.recording) return false;
    for (int i = 0; i < 25; ++i) {
        c.timestamp_ms += Market::interval_ms;
        send();
    }
    s.disconnect();
    if (!wait([&]{return !s.saving;})) return false;
    s.openReplay(name);
    if (!wait([&]{return !s.loading;})) return false;
    if (s.total != 26 || s.market.last() != 0 || s.symbol != L"NVDA" || s.market.timestamp_ms(0) != first)
        return false;
    s.rate = 4;
    s.tick(100);
    if (!wait([&]{return s.market.last() == 4;})) return false;
    s.playPause();
    s.tick(500);
    if (s.market.last() != 4) return false;
    s.singleStep();
    if (!wait([&]{return s.market.last() == 5 && s.paused;})) return false;
    s.seekTo(20);
    if (!wait([&]{return !s.loading;})) return false;
    if (s.market.last() != 20 || s.market.timestamp_ms(20) != first + 2000) return false;
    s.seekTo(25);
    if (!wait([&]{return !s.loading;})) return false;
    s.playPause();
    if (!wait([&]{return !s.loading;})) return false;
    if (s.market.last() != 0 || s.paused) return false;
    // Test shutdown with a pending queue and a second symbol. A source switch
    // must leave the previous file intact even when writes are still pending.
    s.change(Source::Futu);
    if (s.hasData() || s.recording || s.connected) return false;
    s.symbol = L"AAPL";
    c.bid = 19001; c.ask = 19002; c.bids[0] = 50; c.asks[0] = 35;
    c.timestamp_ms = first;
    send();
    s.connected = true;
    s.record(second);
    for (int i = 0; i < 50; ++i) {
        c.timestamp_ms += Market::interval_ms;
        send();
    }
    s.shutdown();
    s.change(Source::Futu);
    if (!wait([&]{return !s.saving;}) || s.saveFailed) return false;
    s.openReplay(second, true);
    if (!wait([&]{return !s.loading;})) return false;
    return s.symbol == L"AAPL" && s.total == 51 && s.market.at(50).bid == c.bid &&
           s.market.timestamp_ms(50) == c.timestamp_ms;
}

} // namespace bm
