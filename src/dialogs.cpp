#include "dialogs.hpp"
#include "recording.hpp"
#include "symbols.hpp"

#include <commctrl.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

namespace bm {
namespace {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Kind = DialogKind;
using R = D2D1_RECT_F;
using Point = D2D1_POINT_2F;
constexpr unsigned panel = 0x151e29, inset = 0x0f1824, line = 0x2d3c4e, ink = 0xe9f0fa;
constexpr unsigned muted = 0x9dafc4, accent = 0x77beff, green = 0x4ed5b4, warn = 0xffb475;
constexpr int editBase = 4600;
constexpr int rowBase = 100;
constexpr std::array<double, 7> speeds{.25, .5, 1, 2, 4, 8, 16};
constexpr const wchar_t* rates[]{L"0.25×", L"0.5×", L"1×", L"2×", L"4×", L"8×", L"16×"};
enum Control {
    Nothing, Close, Submit, Cancel, OpenReplay, Edit0, Edit1, Up, Drives, RecordingFolder,
    ReplayFolder, Browse0, Browse1, Restore, ScrollTrack, ClearQuery, Go
};
struct Hit { int id; R box; };
bool inside(R r, Point p) {
    return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom;
}
R rect(float x, float y, float w, float h) { return {x, y, x+w, y+h}; }

fs::path userPath(std::wstring text) {
    text = trim(text);
    if (text.size() >= 2 && text.front() == L'"' && text.back() == L'"')
        text = text.substr(1, text.size()-2);
    return fs::path(text).make_preferred().lexically_normal();
}

struct Catalog {
    Symbols symbols;
    bool remote = false;
    std::wstring status = L"本地常用标的";
};

// One request at a time. Results outlive the panel and are keyed by local port.
// Polling stays on the UI thread, including the final swap of the result list.
struct Lookup {
    struct Entry { std::shared_ptr<Catalog> catalog; Clock::time_point requested; };
    std::map<unsigned short, Entry> cache;
    std::shared_ptr<Catalog> source = std::make_shared<Catalog>(), incoming;
    std::atomic_bool ready{};
    unsigned short loadingPort{};
    Clock::time_point due{};
    std::jthread worker;

    void select(unsigned short port, bool offline) {
        auto it = cache.find(port);
        source = it != cache.end() && it->second.catalog ? it->second.catalog : std::make_shared<Catalog>();
        due = !offline && port ? Clock::now() + 350ms : Clock::time_point{};
    }
    bool collect() {
        worker.join();
        ready = false;
        if (!incoming) return false;
        auto& current = cache[loadingPort].catalog;
        if (!incoming->remote && current && current->remote)
            current->status = L"刷新失败，显示上次富途列表";
        else current = std::move(incoming);
        incoming.reset();
        return true;
    }
    bool poll(unsigned short port) {
        bool changed = false;
        if (ready && collect() && port && port == loadingPort) {
            source = cache[port].catalog;
            changed = true;
        }
        if (!port || due == Clock::time_point{} || Clock::now() < due) return changed;
        if (worker.joinable()) {
            // Keep the replacement request due. The next timer will start it
            // after the socket reader exits, without waiting on the UI thread.
            if (port != loadingPort) worker.request_stop();
            else if (!worker.get_stop_token().stop_requested()) due = {};
            return changed;
        }
        due = {};
        auto& entry = cache[port];
        if (entry.catalog && Clock::now() - entry.requested < 90s) return changed;
        entry.requested = Clock::now();
        loadingPort = port;
        worker = std::jthread([this, port](std::stop_token stop) {
            auto data = std::make_shared<Catalog>();
            try {
                auto symbols = fetchFutuSymbols(port, stop);
                for (const auto& row : symbols) {
                    if (stop.stop_requested()) break;
                    data->symbols.add(wide(row.symbol), wide(row.name), row.etf);
                }
                data->remote = true;
                data->status = L"富途 OpenD  ·  " + std::to_wstring(symbols.size()) + L" 个标的";
            } catch (const std::exception& ex) {
                data->status = L"使用本地候选  ·  " + wide(ex.what());
            }
            if (!stop.stop_requested()) incoming = std::move(data);
            else data.reset();
            ready = true;
        });
        return true;
    }
};

// The directory field also accepts pasted file paths. Validate a new suffix
// before creating directories, even when the suggested file name is present.
bool pastedFile(const fs::path& path) {
    std::error_code error;
    return path.has_extension() ? !fs::is_directory(path,error) : fs::is_regular_file(path,error);
}

struct FileRow {
    fs::path path;
    bool directory;
    std::wstring size;
};

// One background enumerator, at most one queued path. Switching directories
// cancels the previous request, including synchronous Win32 directory I/O.
// The worker never reads the active dialog, its controls, or the render target.
class DirectoryReader {
    struct Cancelled {};
    struct Request {
        fs::path path;
        bool foldersOnly, required;
        std::stop_token cancel;
    };
public:
    struct Listing {
        std::vector<FileRow> files;
        std::wstring error;
    };
private:
    std::mutex mutex_;
    std::condition_variable wake_;
    std::stop_source stop_{std::nostopstate};
    std::optional<Request> next_;
    std::optional<Listing> result_;
    std::vector<Listing> release_;
    std::jthread worker_; // Join before destroying the mailbox.

    static Listing enumerate(const Request& request) {
        Listing list;
        if (request.cancel.stop_requested()) return list;
        std::error_code ec;
        fs::directory_iterator it(request.path,ec), end;
        if (ec == std::errc::no_such_file_or_directory && !request.required) return list;
        for (; !ec && it != end; it.increment(ec)) {
            if (request.cancel.stop_requested()) return {};
            const auto& entry = *it;
            std::error_code error;
            const bool dir = entry.is_directory(error);
            if (error || (!dir && (request.foldersOnly || !recording::isRecordingPath(entry.path())))) continue;
            std::wstring description = L"文件夹";
            if (!dir) {
                const auto size = entry.file_size(error);
                description = error ? L"行情" : std::to_wstring((size+1023)/1024)+L" KB";
            }
            list.files.push_back({entry.path(),dir,std::move(description)});
        }
        if (ec) list.error = ec == std::errc::no_such_file_or_directory
            ? L"目录不存在，请选择其他位置" : L"无法读取此目录，请检查路径和访问权限";
        if (request.cancel.stop_requested()) return {};
        std::sort(list.files.begin(),list.files.end(),[&](const FileRow& a,const FileRow& b) {
            if (request.cancel.stop_requested()) throw Cancelled{};
            if (a.directory != b.directory) return a.directory;
            return a.directory ? a.path < b.path : a.path > b.path;
        });
        return list;
    }
    void run(std::stop_token exit) {
        for (;;) {
            std::optional<Request> request;
            std::vector<Listing> discard;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock,[&]{ return exit.stop_requested() || next_ || !release_.empty(); });
                if (exit.stop_requested()) return;
                request = std::exchange(next_,{});
                discard.swap(release_);
            }
            if (!request) continue;
            Listing list;
            try { list = enumerate(*request); }
            catch (const Cancelled&) { continue; }
            catch (const std::exception&) { list.error = L"读取目录失败，请选择其他位置"; }
            std::lock_guard lock(mutex_);
            if (!request->cancel.stop_requested()) result_ = std::move(list);
        }
    }
    void stop() {
        if (stop_.request_stop() && !result_)
            CancelSynchronousIo(worker_.native_handle());
        next_.reset();
    }
public:
    ~DirectoryReader() {
        if (!worker_.joinable()) return;
        std::lock_guard lock(mutex_);
        worker_.request_stop();
        stop();
        wake_.notify_one();
    }
    void cancel(std::vector<FileRow>& shown) {
        if (!worker_.joinable()) { shown.clear(); result_.reset(); return; }
        std::lock_guard lock(mutex_);
        stop();
        // Free large path collections off the UI thread as well.
        if (!shown.empty()) release_.push_back({std::exchange(shown,{}),{}});
        if (result_) {
            release_.push_back(std::move(*result_));
            result_.reset();
        }
        if (!release_.empty()) wake_.notify_one();
    }
    void start(const fs::path& path,bool foldersOnly,bool required,bool synchronous) {
        if (synchronous) {
            // Deterministic headless screenshots have no UI message pump.
            auto list = enumerate({path,foldersOnly,required,{}});
            std::lock_guard lock(mutex_);
            result_ = std::move(list);
            return;
        }
        if (!worker_.joinable()) worker_ = std::jthread([this](std::stop_token t){run(t);});
        std::lock_guard lock(mutex_);
        stop_ = std::stop_source{};
        next_ = Request{path,foldersOnly,required,stop_.get_token()};
        wake_.notify_one();
    }
    std::optional<Listing> take() {
        std::lock_guard lock(mutex_);
        return std::exchange(result_,{});
    }
};

// DirectWrite text uses the same DPI-independent coordinates as hit testing.
struct Canvas {
    enum Font { Body, Small, Heading, Strong, Count };
    ID2D1RenderTarget* target{};
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fonts[Count];
    bool init(ID2D1RenderTarget* rt, IDWriteFactory* write) {
        if (target != rt) {
            target = rt;
            brush.Reset();
        }
        if (!brush && FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(ink), &brush))) return false;
        constexpr float size[]{13, 12, 18, 13};
        for (int i=0; i<Count; ++i) {
            if (fonts[i]) continue;
            if (FAILED(write->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                        i >= Heading ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size[i], L"zh-CN",
                        &fonts[i]))) return false;
            fonts[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            fonts[i]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(write->CreateEllipsisTrimmingSign(fonts[i].Get(), &ellipsis))) {
                DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                fonts[i]->SetTrimming(&trimming, ellipsis.Get());
            }
        }
        return true;
    }
    ID2D1Brush* color(unsigned c, float opacity=1) {
        brush->SetColor(D2D1::ColorF(c, opacity));
        return brush.Get();
    }
    void box(R r, unsigned c, float radius=0, float opacity=1) {
        if (radius) target->FillRoundedRectangle(D2D1::RoundedRect(r,radius,radius),color(c,opacity));
        else target->FillRectangle(r,color(c,opacity));
    }
    void edge(R r, unsigned c, float radius=5) {
        target->DrawRoundedRectangle(D2D1::RoundedRect(r,radius,radius), color(c));
    }
    void stroke(float x,float y,float x2,float y2,unsigned c,float weight=1) {
        target->DrawLine({x,y},{x2,y2},color(c),weight);
    }
    void text(const std::wstring& s, R r, unsigned c=ink, Font font=Body,
              DWRITE_TEXT_ALIGNMENT align=DWRITE_TEXT_ALIGNMENT_LEADING, bool wrap=false) {
        if (r.right <= r.left || r.bottom <= r.top) return;
        fonts[font]->SetTextAlignment(align);
        fonts[font]->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        target->DrawText(s.c_str(), static_cast<UINT32>(s.size()), fonts[font].Get(), r,
                         color(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
};
} // namespace

struct Dialogs::Impl : Canvas {
    HWND parent{};
    bool offline = true;
    Kind kind = Kind::None;
    Folders folders, drafts;
    fs::path directory;
    std::wstring message, warning;
    std::vector<std::wstring> subscribed;
    std::optional<DialogResult> result;
    Lookup lookup;
    std::vector<Security> matches;
    DirectoryReader reader;
    std::vector<FileRow> files;
    std::vector<Hit> hits;
    int selection = -1, scroll = 0, page = 7, hover = Nothing;
    bool userSelected = false, scrolling = false;
    float rowHeight = 34;
    R body{}, menu{}, track{}, thumb{}, speedAnchor{};
    float grabOffset{};
    int browse = -1;
    bool driveList = false, reading = false;
    int speedIndex = 2;
    std::wstring fields[2];
    HWND edits[2]{};
    RECT positions[2]{};
    HFONT font{};
    HBRUSH backgroundBrush{};
    int focus = 0;
    bool changing = false, focusPending = true, composing = false;
    float dpi = 96;

    ~Impl() {
        for (auto edit : edits) if (edit && IsWindow(edit)) DestroyWindow(edit);
        if (font) DeleteObject(font);
        if (backgroundBrush) DeleteObject(backgroundBrush);
    }
    void invalidate() const { if (parent) InvalidateRect(parent,nullptr,FALSE); }
    bool searching() const { return kind == Kind::Search; }
    bool picking() const { return kind == Kind::Record || kind == Kind::Replay || browse >= 0; }
    int count() const {
        if (kind == Kind::Speed) return static_cast<int>(speeds.size());
        return static_cast<int>(searching() ? matches.size() : files.size());
    }
    unsigned short port() const {
        if (fields[1].empty() || fields[1].size() > 5 ||
            fields[1].find_first_not_of(L"0123456789") != std::wstring::npos) return 0;
        const auto n = std::wcstoul(fields[1].c_str(), nullptr, 10);
        return n <= 65535 ? static_cast<unsigned short>(n) : 0;
    }
    void reveal() {
        if (selection >= 0) scroll = std::clamp(scroll, selection-page+1, selection);
        scroll = std::clamp(scroll, 0, std::max(0,count()-page));
    }
    void search(bool retain = false) {
        const auto previous = retain && userSelected && selection >= 0 && selection < count()
                            ? matches[selection].code : L"";
        matches = lookup.source->symbols.search(fields[0]);
        userSelected = false;
        selection = matches.empty() ? -1 : 0;
        for (int i=0; i<count(); ++i) if (matches[i].code == previous) {
            selection = i;
            userSelected = true;
        }
        reveal();
    }
    void changed(int index, std::wstring text) {
        fields[index] = std::move(text);
        warning.clear();
        if (searching()) {
            if (index) lookup.select(port(),offline);
            search(index != 0);
        } else if (picking()) {
            userSelected = false;
            selection = -1;
        }
        invalidate();
    }

    static LRESULT CALLBACK editProc(HWND child,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR,DWORD_PTR ptr) {
        auto& self = *reinterpret_cast<Impl*>(ptr);
        if (msg == WM_NCDESTROY) {
            RemoveWindowSubclass(child,editProc,1);
            for (auto& edit : self.edits) if (edit == child) edit = nullptr;
        }
        if (msg == WM_IME_STARTCOMPOSITION) self.composing = true;
        if (msg == WM_IME_ENDCOMPOSITION || msg == WM_KILLFOCUS) self.composing = false;
        if (msg == WM_ERASEBKGND && self.backgroundBrush) {
            RECT area{};
            GetClientRect(child, &area);
            FillRect(reinterpret_cast<HDC>(wp), &area, self.backgroundBrush);
            return TRUE;
        }
        if (msg == WM_CONTEXTMENU) return 0;
        if (msg == WM_MOUSEWHEEL) return SendMessage(self.parent,msg,wp,lp);
        if (msg == WM_KEYDOWN && !self.composing) {
            if (wp == 'A' && (GetKeyState(VK_CONTROL)&0x8000)) {
                SendMessage(child,EM_SETSEL,0,-1);
                return 0;
            }
            if ((self.searching() && (wp == 'O' || wp == VK_OEM_COMMA) &&
                 (GetKeyState(VK_CONTROL)&0x8000)) ||
                wp == VK_RETURN || wp == VK_ESCAPE || wp == VK_TAB ||
                wp == VK_UP || wp == VK_DOWN || wp == VK_PRIOR || wp == VK_NEXT)
                return SendMessage(self.parent,msg,wp,lp);
        }
        if (msg == WM_CHAR && (wp == 1 || wp == 15 || wp == VK_RETURN || wp == VK_TAB || wp == VK_ESCAPE))
            return 0;
        return DefSubclassProc(child,msg,wp,lp);
    }
    void hideFields() {
        for (auto edit : edits) if (edit && IsWindowVisible(edit)) ShowWindow(edit,SW_HIDE);
        focusPending = true;
    }
    void createFields() {
        if (!parent || edits[0]) return;
        backgroundBrush = CreateSolidBrush(RGB(15,24,36));
        for (int i=0; i<2; ++i) {
            edits[i] = CreateWindowEx(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL,
                0,0,0,0,parent,reinterpret_cast<HMENU>(INT_PTR(editBase+i)),GetModuleHandle(nullptr),nullptr);
            if (!edits[i] || !SetWindowSubclass(edits[i], editProc, 1, reinterpret_cast<DWORD_PTR>(this)))
                throw std::runtime_error("无法初始化输入框");
        }
    }
    void focusField(int index, bool selectAll = true) {
        focus = index;
        if (parent && edits[index]) {
            SetFocus(edits[index]);
            if (selectAll) SendMessage(edits[index], EM_SETSEL, 0, -1);
        }
        invalidate();
    }
    void setField(int i, std::wstring value) {
        fields[i] = std::move(value);
        if (!edits[i]) return;
        changing = true;
        SetWindowText(edits[i],fields[i].c_str());
        SendMessage(edits[i],EM_SETSEL,fields[i].size(),fields[i].size());
        changing = false;
    }
    void prepareFields() {
        hideFields();
        createFields();
        if (!parent) return;
        for (int i = 0; i < 2; ++i) {
            SendMessage(edits[i], EM_LIMITTEXT, searching() ? (i ? 5 : 120) : 32767, 0);
            setField(i,fields[i]);
        }
    }
    void field(int i, R r, const std::wstring& hint = {}, float lead = 11, float trail = 10) {
        const bool focused = focus == i;
        box(r,inset,5);
        edge(r,focused ? 0x4a9fe9 : 0x35485d);
        hits.push_back({Edit0+i,r});
        R inner{r.left+lead, r.top, r.right-trail, r.bottom};
        if (!parent) {
            text(fields[i].empty() ? hint : fields[i],inner,fields[i].empty()? muted : ink);
            return;
        }
        if (!font) {
            font = CreateFont(-MulDiv(14,int(dpi),96),0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH,
                              L"Microsoft YaHei UI");
            for (auto edit : edits) SendMessage(edit, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        }
        const auto px = [&](float d) { return LONG(std::lround(d*dpi/96.f)); };
        const auto middle = (r.top+r.bottom)*.5f;
        RECT dest{px(inner.left),px(middle-10),px(inner.right),px(middle+11)};
        const HWND edit = edits[i];
        if (!EqualRect(&dest,&positions[i])) {
            SetWindowPos(edit,nullptr,dest.left,dest.top,dest.right-dest.left,dest.bottom-dest.top,
                         SWP_NOZORDER|SWP_NOACTIVATE);
            positions[i]=dest;
        }
        if (!IsWindowVisible(edit)) {
            SendMessage(edit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(hint.c_str()));
            ShowWindow(edit, SW_SHOWNOACTIVATE);
        }
    }
    void stopReading() {
        reading = false;
        reader.cancel(files);
    }
    void receiveFiles() {
        if (!reading) return;
        if (auto list = reader.take()) {
            reading = false;
            files = std::move(list->files);
            if (warning.empty()) warning = std::move(list->error);
            invalidate();
        }
    }
    void navigate(fs::path folder, bool drives = false, bool required = false);
    void beginBrowse(int i);
    void finish(bool accepted, DialogResult value = {});
    void cancel();
    void accept(bool direct=false);
    void activate(int id,bool twice=false);
    void key(WPARAM vk);
    std::optional<LRESULT> input(HWND window,UINT msg,WPARAM wp,LPARAM lp);
    void drawPanel(R bounds);
    void drawRows(R bounds);
    void button(int id, R r, const std::wstring& name, bool primary=false);
    void open(Kind next, const Session& app);
};

void Dialogs::Impl::navigate(fs::path folder, bool drives, bool required) {
    stopReading();
    std::erase_if(hits,[](const Hit& h){return h.id >= rowBase || h.id == ScrollTrack;});
    driveList = drives;
    warning.clear();
    selection = -1;
    scroll = 0;
    userSelected = false;
    if (drives) {
        const DWORD mask = GetLogicalDrives();
        for (int i=0; i<26; ++i)
            if (mask & (1u<<i)) files.push_back({std::wstring(1,wchar_t('A'+i))+L":\\",true,L"驱动器"});
        setField(0,L"");
    } else {
        directory = std::move(folder);
        setField(0,directory.wstring());
        // The default recording directory is created on the first save.
        const bool missingIsError = required || (kind == Kind::Replay && directory != folders.recording);
        reader.start(directory, browse >= 0, missingIsError, offline);
        reading = true;
        if (offline) receiveFiles();
    }
    if (kind == Kind::Replay) setField(1,L"");
    invalidate();
}

void Dialogs::Impl::open(Kind next,const Session& app) {
    stopReading();
    hideFields();
    kind = next;
    result.reset();
    hits.clear();
    menu = track = thumb = {};
    browse = -1;
    scrolling = false;
    hover = Nothing;
    warning.clear();
    userSelected = false;
    selection = -1;
    scroll = 0;
    focus = 0;
    if (searching()) {
        fields[0].clear();
        fields[1] = std::to_wstring(app.port);
        lookup.select(app.port,offline);
        search();
    } else if (kind == Kind::Folders) {
        drafts = folders;
        fields[0]=folders.recording.wstring();
        fields[1]=folders.replay.wstring();
    } else if (picking()) {
        if (kind == Kind::Record) {
            SYSTEMTIME t{};
            GetLocalTime(&t);
            wchar_t suffix[64]{};
            swprintf_s(suffix,L"-%04u%02u%02u-%02u%02u%02u.ddr",t.wYear,t.wMonth,t.wDay,
                       t.wHour,t.wMinute,t.wSecond);
            const auto code = ticker(app.symbol);
            fields[1] = L"FUTU-" + (code.empty() ? std::wstring(L"DepthDesk") : code) + suffix;
        }
        navigate(kind == Kind::Record ? folders.recording : folders.replay);
        focus = 1;
    } else if (kind == Kind::Speed) {
        speedAnchor = app.layout.buttons[Speed];
        const auto pos = std::find(speeds.begin(),speeds.end(),app.rate);
        speedIndex = pos == speeds.end() ? 2 : static_cast<int>(pos - speeds.begin());
        selection = speedIndex;
    }
    if (searching() || picking() || kind == Kind::Folders) prepareFields();
    else if (parent) SetFocus(parent);
    invalidate();
}

void Dialogs::Impl::beginBrowse(int i) {
    drafts = {userPath(fields[0]), userPath(fields[1])};
    browse = i;
    auto start = i ? drafts.replay : drafts.recording;
    if (!start.is_absolute()) start = i ? folders.replay : folders.recording;
    focus = 0;
    navigate(start);
    prepareFields();
}

void Dialogs::Impl::finish(bool accepted,DialogResult value) {
    stopReading();
    if (browse >= 0) {
        if (accepted) (browse == 0 ? drafts.recording : drafts.replay) = value.path;
        focus = browse;
        browse = -1;
        warning.clear();
        fields[0] = drafts.recording.wstring();
        fields[1] = drafts.replay.wstring();
        prepareFields();
    } else {
        value.kind = kind;
        value.accepted = accepted;
        result = std::move(value);
        kind = Kind::None;
        hideFields();
        if (parent && IsWindow(parent)) SetFocus(parent);
    }
    hits.clear();
    invalidate();
}
void Dialogs::Impl::cancel() { finish(false); }

void Dialogs::Impl::accept(bool direct) {
    DialogResult value;
    if (searching()) {
        value.port = port();
        value.code = direct || selection < 0 ? ticker(fields[0]) : matches[selection].code;
        if (!value.port || value.code.empty()) {
            warning = value.port ? L"请选择标的，或输入有效的美股代码" : L"请输入 1 至 65535 之间的端口";
            focusField(value.port ? 0 : 1);
            return;
        }
    } else if (kind == Kind::Speed) {
        value.rate = speeds[selection];
    } else if (kind == Kind::Folders && browse < 0) {
        value.folders = {userPath(fields[0]),userPath(fields[1])};
        if (!value.folders.recording.is_absolute() || !value.folders.replay.is_absolute()) {
            warning = L"请输入两个完整的目录路径";
            focusField(value.folders.recording.is_absolute() ? 1 : 0);
            return;
        }
    } else if (picking()) {
        auto base = userPath(fields[0]);
        std::error_code error;
        const bool selectedFolder = userSelected && selection >= 0 && files[selection].directory;
        if (browse >= 0) {
            value.path = selectedFolder ? files[selection].path : base;
            if (!value.path.is_absolute()) { warning=L"请选择一个目录"; return; }
        } else {
            auto name = userPath(fields[1]);
            if (selectedFolder) { navigate(files[selection].path); return; }
            // A pasted full path works in either field, including a new file
            // in a directory that does not yet exist.
            if (base != directory && pastedFile(base))
                value.path = base;
            else if (!name.empty()) value.path = name.is_absolute() ? name : (base/name);
            else { warning = L"请选择录制文件或输入完整路径"; return; }
            value.path = value.path.lexically_normal();
            if (!value.path.is_absolute()) { warning = L"请输入完整路径"; return; }
            if (fs::is_directory(value.path,error)) { navigate(value.path); return; }
            if (value.path.extension().empty() && kind == Kind::Record) value.path += L".ddr";
            if (!recording::isRecordingPath(value.path)) {
                warning = kind == Kind::Record ? L"录制文件名请使用 .ddr 扩展名" : L"请选择 .ddr 录制文件";
                return;
            }
            if (kind == Kind::Record) {
                if (fs::exists(value.path,error)) {
                    warning = L"文件已存在，请更换文件名以保护已有录制";
                    focusField(1);
                    return;
                }
                if (error) { warning = L"无法检查目标文件"; return; }
                fs::create_directories(value.path.parent_path(),error);
                if (error) { warning = L"无法创建目录，请检查路径和写入权限"; return; }
            } else if (!fs::is_regular_file(value.path,error)) {
                warning = L"没有找到该文件，请检查文件名";
                return;
            }
        }
    }
    finish(true,std::move(value));
}

void Dialogs::Impl::activate(int id,bool twice) {
    warning.clear();
    if (id >= rowBase) {
        const int i=id-rowBase;
        if (i < 0 || i >= count()) return;
        selection=i;
        userSelected=true;
        if (kind == Kind::Speed) accept();
        else if (searching()) { if (twice) accept(); }
        else if (picking()) {
            if (files[i].directory) {
                if (twice) navigate(files[i].path);
                else if (kind == Kind::Replay) setField(1,L"");
            } else {
                setField(1,files[i].path.filename().wstring());
                if (twice) accept();
            }
        }
    } else switch (id) {
    case Close: case Cancel: cancel(); break;
    case Submit: accept(); break;
    case OpenReplay: {
        DialogResult value;
        value.openReplay = true;
        finish(true,std::move(value));
        break;
    }
    case ClearQuery:
        setField(0,L""); search(); focusField(0); break;
    case Edit0: case Edit1: focusField(id-Edit0); break;
    case Up:
        if (!driveList && directory.has_relative_path()) navigate(directory.parent_path());
        else navigate({},true);
        break;
    case Drives: navigate({},true); break;
    case RecordingFolder: navigate(folders.recording); break;
    case ReplayFolder: navigate(folders.replay); break;
    case Browse0: case Browse1: beginBrowse(id-Browse0); break;
    case Restore: {
        auto values=offline ? folders : defaultFolders();
        setField(0,values.recording.wstring()); setField(1,values.replay.wstring());
        break;
    }
    case Go: {
        auto path = userPath(fields[0]);
        if (!path.is_absolute()) { warning=L"请输入完整目录路径"; break; }
        if (browse < 0 && pastedFile(path)) accept();
        else navigate(path,false,true);
        break;
    }
    default: break;
    }
    invalidate();
}

void Dialogs::Impl::key(WPARAM vk) {
    if (vk == VK_ESCAPE) { cancel(); return; }
    if (searching() && (GetKeyState(VK_CONTROL)&0x8000) &&
        (vk=='O' || vk==VK_OEM_COMMA)) {
        DialogResult value;
        value.openReplay = vk=='O';
        value.settings = vk==VK_OEM_COMMA;
        finish(true,std::move(value));
        return;
    }
    if (vk == VK_RETURN) {
        if (picking() && userSelected && selection >= 0 && files[selection].directory)
            navigate(files[selection].path);
        else if (picking() && focus == 0 && !userSelected && userPath(fields[0]) != directory)
            activate(Go,false);
        else accept((GetKeyState(VK_CONTROL)&0x8000) != 0);
    } else if (vk == VK_TAB && (searching() || picking() || kind == Kind::Folders)) {
        focusField(browse >= 0 ? 0 : 1-focus);
    } else if ((vk == VK_UP || vk == VK_DOWN || vk == VK_PRIOR || vk == VK_NEXT) &&
               (searching() || picking() || kind == Kind::Speed) && count()) {
        const int delta = vk == VK_DOWN ? 1 : vk == VK_UP ? -1 : vk == VK_NEXT ? page : -page;
        selection = std::clamp(selection+delta,0,count()-1);
        userSelected = true;
        if (picking() && !files[selection].directory) setField(1,files[selection].path.filename().wstring());
        reveal();
    }
    invalidate();
}

std::optional<LRESULT> Dialogs::Impl::input(HWND window,UINT msg,WPARAM wp,LPARAM lp) {
    if (msg == WM_CTLCOLOREDIT && lp && (reinterpret_cast<HWND>(lp) == edits[0] ||
                                         reinterpret_cast<HWND>(lp) == edits[1])) {
        auto dc = reinterpret_cast<HDC>(wp);
        SetTextColor(dc,RGB(233,240,250));
        SetBkColor(dc,RGB(15,24,36));
        return reinterpret_cast<LRESULT>(backgroundBrush);
    }
    if (msg == WM_DPICHANGED) {
        for (auto edit : edits) if (edit) SendMessage(edit,WM_SETFONT,0,0);
        if (font) DeleteObject(font);
        font = nullptr;
    }
    if (msg == WM_TIMER && lookup.ready && !searching()) lookup.collect();
    if (kind == Kind::None) return {};
    if (msg == WM_TIMER) {
        receiveFiles();
        if (searching() && lookup.poll(port())) { search(true); invalidate(); }
        return {};
    }
    if (msg == WM_COMMAND && LOWORD(wp) >= editBase && LOWORD(wp) < editBase+2) {
        int i = LOWORD(wp)-editBase;
        if (!changing && HIWORD(wp) == EN_CHANGE) {
            const auto len = GetWindowTextLength(edits[i]);
            std::wstring buffer(static_cast<std::size_t>(len)+1,L'\0');
            buffer.resize(GetWindowText(edits[i],buffer.data(),len+1));
            changed(i,std::move(buffer));
        }
        if (HIWORD(wp)==EN_SETFOCUS) { focus=i; invalidate(); }
        return 0;
    }
    if (msg == WM_KEYDOWN) { key(wp); return 0; }
    if (msg == WM_CHAR || msg == WM_CONTEXTMENU || msg == WM_KEYUP) return 0;
    if (msg == WM_SETCURSOR && LOWORD(lp)==HTCLIENT) {
        auto pointer = hover == Edit0 || hover == Edit1 ? IDC_IBEAM : hover ? IDC_HAND : IDC_ARROW;
        SetCursor(LoadCursor(nullptr,pointer));
        return TRUE;
    }
    if (msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) scrolling=false;
    if (msg == WM_MOUSEWHEEL) {
        const auto amount = GET_WHEEL_DELTA_WPARAM(wp);
        if (kind == Kind::Speed) key(amount > 0 ? VK_UP : VK_DOWN);
        else if (searching() || picking()) {
            scroll = std::clamp(scroll+(amount>0 ? -3 : 3),0,std::max(0,count()-page));
            invalidate();
        }
        return 0;
    }
    if (msg == WM_MOUSELEAVE) { hover=Nothing; invalidate(); return {}; }
    if (msg < WM_MOUSEFIRST || msg > WM_MOUSELAST) return {};
    Point point{GET_X_LPARAM(lp)*96.f/dpi, GET_Y_LPARAM(lp)*96.f/dpi};
    if (scrolling) {
        if (msg == WM_LBUTTONUP) {
            scrolling = false;
            if (window && GetCapture()==window) ReleaseCapture();
        } else if (msg == WM_MOUSEMOVE) {
            const float travel = track.bottom - track.top - (thumb.bottom-thumb.top);
            const int maxScroll = std::max(0,count()-page);
            if (travel > 0) scroll = std::clamp(int(std::lround((point.y-track.top-grabOffset)
                                                *maxScroll/travel)),0,maxScroll);
            invalidate();
        }
        return 0;
    }
    int id=Nothing;
    for (auto it=hits.rbegin(); it!=hits.rend(); ++it) {
        if (inside(it->box,point)) { id=it->id; break; }
    }
    if (hover != id) { hover=id; invalidate(); }
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
        if (!inside(menu,point)) cancel();
        else if (id == ScrollTrack) {
            if (inside(thumb,point)) {
                scrolling=true;
                grabOffset=point.y-thumb.top;
                if (window) SetCapture(window);
            } else {
                const int delta = point.y < thumb.top ? -page : page;
                scroll=std::clamp(scroll+delta,0,std::max(0,count()-page));
                invalidate();
            }
        } else if (id != Nothing) activate(id,msg==WM_LBUTTONDBLCLK);
    }
    return 0;
}

void Dialogs::Impl::button(int id,R r,const std::wstring& name,bool primary) {
    const bool hot = hover==id;
    box(r,primary ? (hot?0x88cbff:0x65b7fc) : (hot?0x30445c:0x233143),5);
    if (!primary) edge(r,hot ? 0x4b6582 : 0x314258);
    text(name,r,primary ? 0x081b2c : ink,primary ? Strong : Body,DWRITE_TEXT_ALIGNMENT_CENTER);
    hits.push_back({id,r});
}

void Dialogs::Impl::drawRows(R rows) {
    body = rows;
    const float w = rows.right-rows.left;
    const float x = rows.left;
    const float available = rows.bottom-rows.top;
    page=std::max(1,int(available/33));
    rowHeight=available/page;
    scroll=std::clamp(scroll,0,std::max(0,count()-page));
    box(rows,inset,4);
    if (!count()) {
        auto info = reading ? L"正在读取目录…" :
                    searching() ? L"没有匹配的标的，请尝试输入美股代码" :
                    browse >= 0 ? L"没有子目录，可选择当前目录" :
                    kind==Kind::Record ? L"暂无录制，保存后文件将显示在这里" :
                    L"此目录没有行情文件，请切换目录或粘贴文件路径";
        text(info,rows,muted,Body,DWRITE_TEXT_ALIGNMENT_CENTER);
        return;
    }
    for (int j=0;j<page && j+scroll<count();++j) {
        const int i=j+scroll;
        const float y=rows.top+j*rowHeight;
        const float cy=y+rowHeight*.5f;
        const auto rr=rect(x+1,y+1,w-12,rowHeight-2);
        hits.push_back({rowBase+i,rr});
        const bool active=selection==i;
        if (active || hover==rowBase+i) {
            box(rr,active?0x1b3c59:0x1a2c3d,3);
            if (active) box(rect(x+1,y+6,3,rowHeight-12),accent,1);
        }
        if (searching()) {
            const auto& s = matches[i];
            const bool subscribedHere=std::find(subscribed.begin(),subscribed.end(),s.code)!=subscribed.end();
            text(L"US."+s.code,rect(x+14,y,133,rowHeight),active ? 0xaaddff : ink,Strong);
            text(s.name,rect(x+155,y,w-360,rowHeight),active ? ink : 0xb9c9db);
            text(s.fund ? L"基金 / ETF" : L"股票",rect(rows.right-186,y,78,rowHeight),muted,Small);
            if (subscribedHere) {
                target->FillEllipse({{rows.right-88,cy},3,3},color(green));
                text(L"已订阅",rect(rows.right-78,y,62,rowHeight),green,Small);
            } else if (active) {
                text(L"Enter ↵",rect(rows.right-88,y,65,rowHeight),accent,Small,DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        } else {
            const auto& file=files[i];
            if (file.directory) {
                box(rect(x+15,cy-7,7,5),0x7fb4e4,1);
                box(rect(x+15,cy-5,16,11),0x4c98d5,2);
                box(rect(x+15,cy-2,16,9),0x86c4f8,2);
            } else {
                edge(rect(x+16,cy-8,13,16),green,2);
                stroke(x+19,cy-3,x+26,cy-3,green);
                stroke(x+19,cy+1,x+26,cy+1,green);
            }
            text(driveList ? file.path.wstring() : file.path.filename().wstring(),
                 rect(x+44,y,w-184,rowHeight),active?ink:0xcad7e7);
            text(file.size,rect(rows.right-125,y,100,rowHeight),muted,Small,DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    }
    if (page<count()) {
        track = rect(rows.right-11,rows.top+3,10,available-6);
        const float length=track.bottom-track.top;
        const float size=std::max(23.f,length*page/count());
        thumb=rect(track.left,track.top+(length-size)*scroll/(count()-page),10,size);
        box(rect(thumb.left+2,thumb.top,5,size),hover==ScrollTrack ? accent : 0x405670,3);
        hits.push_back({ScrollTrack,track});
    }
}

void Dialogs::Impl::drawPanel(R bounds) {
    hits.clear();
    const float ww=bounds.right-bounds.left, wh=bounds.bottom-bounds.top;
    if (ww<300 || wh<230) return;
    const bool folderSettings = kind==Kind::Folders && browse<0;
    if (kind == Kind::Speed) {
        const float x=std::clamp(speedAnchor.left,bounds.left+8,bounds.right-122);
        const float y=std::clamp(speedAnchor.bottom+4,bounds.top+6,std::max(bounds.top+6,bounds.bottom-238));
        menu=rect(x,y,114,229);
        box(rect(x+2,y+5,114,229),0x01050a,7,.55f);
        box(menu,panel,7);
        edge(menu,0x3a4d62,7);
        for (int i=0; i<count(); ++i) {
            const auto rr=rect(x+5,y+6+31.f*i,104,30);
            if (i==selection || hover==rowBase+i)
                box(rr,hover==rowBase+i ? 0x284767 : 0x1d354d,4);
            if (i==speedIndex) {
                stroke(x+14,rr.top+15,x+18,rr.top+19,accent,1.6f);
                stroke(x+18,rr.top+19,x+25,rr.top+11,accent,1.6f);
            }
            text(rates[i],rect(x+38,rr.top,68,30),i==speedIndex ? accent : ink);
            hits.push_back({rowBase+i,rr});
        }
        return;
    }
    box(bounds,0x020812,0,.62f);
    const float width=std::min(ww-30,searching()?648.f:picking()?700.f:folderSettings?646.f:466.f);
    const float height=std::min(wh-30,searching()?560.f:picking()?546.f:folderSettings?330.f:230.f);
    const float x=std::floor(bounds.left+(ww-width)*.5f), y=std::floor(bounds.top+(wh-height)*.5f);
    menu=rect(x,y,width,height);
    const float l=x+22, r=menu.right-22, w=r-l, b=menu.bottom;
    box(rect(x-3,y+6,width+6,height+3),0x020609,11,.42f);
    box(menu,panel,9);
    edge(menu,0x36485c,9);
    const auto title = searching()? L"搜索美股标的" : kind==Kind::Record ? L"开始录制" :
                       kind==Kind::Replay ? L"打开行情回放" : browse==0 ? L"选择录制目录" :
                       browse==1 ? L"选择回放目录" : folderSettings ? L"目录设置" :
                       kind==Kind::Error ? L"操作未完成" : L"请确认";
    text(title,rect(l,y+10,w-40,36),ink,Heading);
    auto cross=rect(r-21,y+14,27,27);
    if (hover==Close) box(cross,0x2c3d51,4);
    const float mx=cross.left+13,my=cross.top+13;
    stroke(mx-5,my-5,mx+5,my+5,muted,1.6f);
    stroke(mx+5,my-5,mx-5,my+5,muted,1.6f);
    hits.push_back({Close,cross});
    const auto controlsY=b-51;
    stroke(l,b-65,r,b-65,line);
    std::wstring primary;
    if (searching()) {
        const auto q=rect(l,y+56,w-150,38);
        field(0,q,L"股票代码、中文名或英文名",37,35);
        target->DrawEllipse({{l+17,y+73},6,6},color(muted),1.5f);
        stroke(l+21,y+77,l+26,y+82,muted,1.5f);
        if (!fields[0].empty()) {
            const auto a=q.right-18;
            stroke(a-4,y+71,a+4,y+79,muted,1.4f);
            stroke(a+4,y+71,a-4,y+79,muted,1.4f);
            hits.push_back({ClearQuery,rect(a-13,y+62,26,26)});
        }
        text(L"端口",rect(r-132,y+56,39,38),muted);
        field(1,rect(r-90,y+56,90,38));
        text(L"代码",rect(l+14,y+101,120,32),muted,Small);
        text(L"名称",rect(l+155,y+101,145,32),muted,Small);
        text(L"类型",rect(r-186,y+101,74,32),muted,Small);
        text(L"状态",rect(r-84,y+101,65,32),muted,Small);
        drawRows({l,y+134,r,b-102});
        auto status = lookup.worker.joinable() && lookup.loadingPort==port() ?
                      L"正在更新富途标的列表…" : lookup.source->status;
        if (!port()) status = L"请输入 1 至 65535 之间的端口";
        text(warning.empty() ? status : warning,rect(l,b-100,w-245,33),warning.empty()?muted:warn,Small);
        text(L"↑ ↓ 选择    Ctrl + Enter 按代码添加",rect(r-235,b-100,235,33),muted,Small,
             DWRITE_TEXT_ALIGNMENT_TRAILING);
        button(OpenReplay,rect(l,controlsY,140,34),L"打开回放   Ctrl + O");
        const bool known = selection>=0 && std::find(subscribed.begin(),subscribed.end(),
                                                 matches[selection].code)!=subscribed.end();
        primary = known ? L"查看行情" : L"添加订阅";
    } else if (picking()) {
        button(Up,rect(l,y+55,66,35),L"上一级");
        field(0,rect(l+75,y+55,w-143,35),L"输入目录或粘贴路径");
        button(Go,rect(r-60,y+55,60,35),L"前往");
        const float quick=y+100;
        button(Drives,rect(l,quick,84,29),L"此电脑");
        button(RecordingFolder,rect(l+93,quick,91,29),L"录制目录");
        button(ReplayFolder,rect(l+193,quick,91,29),L"回放目录");
        drawRows({l,y+142,r,b-(browse>=0 ? 104.f : 145.f)});
        if (browse<0) {
            text(L"文件名",rect(l,b-134,58,34),muted);
            field(1,rect(l+60,b-134,w-60,34),kind==Kind::Record ?
                  L"输入录制文件名或完整路径" : L"选择 .ddr 录制文件或粘贴完整路径");
        }
        const auto info = browse>=0 ? L"双击进入子目录，或直接选择当前目录" :
                          kind==Kind::Record ? L"未填写扩展名时自动添加 .ddr，已有录制不会被覆盖" :
                                               L"双击 .ddr 文件开始回放";
        text(warning.empty()?info:warning,rect(l,b-99,w,33),warning.empty()?muted:warn,Small);
        primary=browse>=0 ? L"选择目录" : kind==Kind::Record ? L"开始录制" : L"打开回放";
    } else if (folderSettings) {
        for (int i=0;i<2;++i) {
            const float top=y+57+85*i;
            text(i?L"打开回放时的目录":L"新录制的保存目录",rect(l,top,w,24),muted);
            field(i,rect(l,top+30,w-85,36));
            button(i?Browse1:Browse0,rect(r-76,top+30,76,36),L"浏览…");
        }
        text(warning.empty()?L"保存时会创建尚不存在的目录，之后打开软件仍会沿用。":warning,
             rect(l,b-105,w,33),warning.empty()?muted:warn,Small);
        button(Restore,rect(l,controlsY,102,34),L"恢复默认");
        primary=L"保存设置";
    } else {
        text(message,{l,y+52,r,b-75},ink,Body,DWRITE_TEXT_ALIGNMENT_LEADING,true);
        primary=kind==Kind::Error?L"知道了":L"确认";
    }
    if (kind!=Kind::Error) button(Cancel,rect(r-197,controlsY,78,34),L"取消");
    button(Submit,rect(r-110,controlsY,110,34),primary,true);
    if (focusPending && parent && (searching() || picking() || folderSettings)) {
        focusPending=false;
        focusField(focus);
    }
}

Dialogs::Dialogs():impl_(std::make_unique<Impl>()) {}
Dialogs::~Dialogs() = default;

void Dialogs::init(HWND window,bool offline,const Folders& folders) {
    impl_->parent=window;
    impl_->offline=offline;
    impl_->folders=folders;
    if (window) impl_->dpi=static_cast<float>(GetDpiForWindow(window));
}

void Dialogs::open(DialogKind kind,const Session& app,std::wstring message,
                   std::vector<std::wstring> subscribed) {
    impl_->message=std::move(message);
    impl_->subscribed=std::move(subscribed);
    impl_->open(kind,app);
}
void Dialogs::draw(ID2D1RenderTarget* target,IDWriteFactory* write,R bounds) {
    if (!active() || !impl_->init(target,write)) return;
    impl_->drawPanel(bounds);
}
bool Dialogs::active() const { return impl_->kind!=Kind::None; }
DialogKind Dialogs::kind() const { return impl_->kind; }
std::optional<LRESULT> Dialogs::handle(HWND window,UINT msg,WPARAM wp,LPARAM lp,float dpi) {
    impl_->dpi=dpi;
    return impl_->input(window,msg,wp,lp);
}
std::optional<DialogResult> Dialogs::take() { return std::exchange(impl_->result,{}); }
void Dialogs::reset() { impl_->brush.Reset(); impl_->target=nullptr; }
void Dialogs::setFolders(const Folders& folders) { impl_->folders=folders; }

int Dialogs::selfTest() {
    Session session(Source::Futu);
    session.symbol = session.futuCode = L"NVDA";
    session.port = 11111;
    Dialogs dialogs;
    auto& d=*dialogs.impl_;
    const auto dir=fs::current_path();
    dialogs.init(nullptr,true,{dir,dir});
    dialogs.open(Kind::Search,session);
    d.activate(OpenReplay,false);
    auto replay=dialogs.take();
    if (!replay || !replay->accepted || !replay->openReplay) return 30;
    dialogs.open(Kind::Search,session);
    d.changed(0,L"谷歌");
    d.key(VK_DOWN);
    d.key(VK_RETURN);
    auto result=dialogs.take();
    if (!result || !result->accepted || result->code!=L"GOOG") return 31;
    dialogs.open(Kind::Search,session);
    d.changed(0,L"T");
    d.key(VK_DOWN);
    d.lookup.source->symbols.add(L"US.T",L"AT&T");
    d.search(true);
    if (d.matches[d.selection].code!=L"TSM") return 32;
    d.changed(0,L"US.AAPL");
    d.changed(1,L"70000");
    d.key(VK_RETURN);
    if (!dialogs.active() || d.warning.empty()) return 33;
    d.changed(1,L"12345");
    d.activate(rowBase,true);
    result=dialogs.take();
    if (!result || result->code!=L"AAPL" || result->port!=12345) return 34;
    dialogs.open(Kind::Search,session);
    d.changed(0,L"US.SYNTHETIC_1234567890123456789");
    d.accept(true);
    result=dialogs.take();
    if (!result || result->code!=L"SYNTHETIC_1234567890123456789") return 35;
    dialogs.open(Kind::Folders,session);
    d.activate(Browse0,false);
    d.accept();
    if (d.browse!=-1 || d.kind!=Kind::Folders || d.fields[0]!=dir.wstring()) return 36;
    d.key(VK_RETURN);
    result=dialogs.take();
    if (!result || result->folders.recording!=dir || result->folders.replay!=dir) return 37;
    dialogs.open(Kind::Speed,session);
    d.key(VK_DOWN); d.key(VK_RETURN);
    result=dialogs.take();
    if (!result || result->rate!=2.) return 38;
    dialogs.open(Kind::Record,session);
    if (!d.fields[1].ends_with(L".ddr") || !d.fields[1].starts_with(L"FUTU-NVDA-")) return 39;
    d.key(VK_ESCAPE);
    result=dialogs.take();
    if (!result || result->accepted) return 40;
    dialogs.open(Kind::Confirm,session);
    d.key(VK_ESCAPE);
    if (dialogs.active()) return 41;

    // Isolated file tests use a freshly created directory and remove only
    // these fixtures. No user folders or saved preferences are read.
    const auto root = fs::temp_directory_path() / (L"DepthDesk-Dialog-" +
                        std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64()));
    const auto scratch = root/L"recordings";
    if (!fs::create_directory(root) || !fs::create_directory(scratch)) return 45;
    struct Fixture {
        fs::path folder, sample, csv, events;
        ~Fixture() {
            std::error_code ec;
            fs::remove(sample,ec);
            fs::remove(csv,ec);
            fs::remove(events,ec);
            fs::remove(folder,ec);
            fs::remove(folder.parent_path(),ec);
        }
    } fixture{scratch,scratch/L"行情测试.DdR",scratch/L"行情测试.csv",scratch/L"行情测试.events"};
    for (const auto& file : {fixture.sample,fixture.csv,fixture.events}) {
        std::ofstream out(file,std::ios::binary);
        out << "untouched";
    }
    dialogs.init(nullptr,true,{scratch,scratch});
    dialogs.open(Kind::Record,session);
    d.changed(1,fixture.sample.wstring());
    d.accept();
    if (!dialogs.active() || d.warning.empty() || fs::file_size(fixture.sample)!=9) return 46;
    d.changed(1,L"default.ddr");
    d.changed(0,(scratch/L"new.csv").wstring());
    d.accept();
    if (!dialogs.active() || d.warning.empty() || fs::exists(scratch/L"new.csv")) return 59;
    d.changed(0,(scratch/L"new.ddr").wstring());
    d.accept();
    result=dialogs.take();
    if (!result || result->path!=scratch/L"new.ddr" || fs::exists(result->path)) return 47;
    dialogs.open(Kind::Record,session);
    d.changed(1,L"无扩展名");
    d.accept();
    result=dialogs.take();
    if (!result || result->path!=scratch/L"无扩展名.ddr" || fs::exists(result->path)) return 57;
    dialogs.open(Kind::Replay,session);
    d.activate(RecordingFolder,false);
    if (d.files.size()!=1 || d.files.front().path!=fixture.sample) return 48;
    for (const auto& file : {fixture.csv,fixture.events}) {
        d.changed(1,file.wstring());
        d.accept();
        if (!dialogs.active() || d.warning.empty()) return 58;
        d.changed(0,file.wstring());
        d.activate(Go);
        if (!dialogs.active() || d.warning.empty()) return 60;
        d.activate(RecordingFolder);
    }
    d.activate(rowBase,true);
    result=dialogs.take();
    if (!result || result->path!=fixture.sample) return 49;
    dialogs.open(Kind::Replay,session);
    d.changed(1,L"\""+fixture.sample.wstring()+L"\"");
    d.key(VK_RETURN);
    result=dialogs.take();
    if (!result || result->path!=fixture.sample) return 50;
    dialogs.open(Kind::Folders,session);
    d.beginBrowse(1);
    d.activate(Up,false);
    d.cancel();
    if (!dialogs.active() || d.fields[1]!=scratch.wstring()) return 51;
    d.beginBrowse(1);
    d.activate(Up,false);
    d.accept();
    if (!dialogs.active() || d.fields[1]!=scratch.parent_path().wstring()) return 52;
    d.accept();
    result=dialogs.take();
    if (!result || result->folders.recording!=scratch || result->folders.replay!=scratch.parent_path())
        return 53;

    // Exercise the interactive worker without a window, real symbols, or any
    // persistent files. Only the last navigation may populate the picker.
    dialogs.init(nullptr,false,{scratch,scratch});
    auto settle = [&] {
        const auto deadline = Clock::now()+3s;
        while (d.reading && Clock::now()<deadline) {
            dialogs.handle(nullptr,WM_TIMER,1,0,96);
            if (d.reading) std::this_thread::sleep_for(1ms);
        }
        return !d.reading;
    };
    dialogs.open(Kind::Replay,session);
    for (int i=0; i<32; ++i) {
        d.navigate(root/L"missing",false,true);
        d.navigate(scratch);
    }
    if (!settle() || !d.warning.empty() || d.files.size()!=1 ||
        d.files.front().path!=fixture.sample) return 54;
    d.navigate(root/L"missing",false,true);
    if (!settle() || d.warning.empty() || !d.files.empty()) return 55;
    d.navigate(scratch);
    d.cancel();
    dialogs.open(Kind::Folders,session);
    d.beginBrowse(1);
    d.navigate(root);
    if (!settle() || !d.warning.empty() || d.files.size()!=1 ||
        d.files.front().path!=scratch || !d.files.front().directory) return 56;
    return 0;
}

int Dialogs::liveTest() {
    Lookup lookup;
    lookup.due=Clock::now();
    lookup.poll(11111);
    const auto until=Clock::now()+30s;
    while (!lookup.ready && Clock::now()<until) std::this_thread::sleep_for(10ms);
    if (!lookup.ready) return 43;
    lookup.poll(11111);
    const auto hits=lookup.source->symbols.search(L"US.COST");
    return lookup.source->remote && !hits.empty() && hits.front().code==L"COST" &&
           !hits.front().keywords.empty() ? 0 : 44;
}

} // namespace bm
