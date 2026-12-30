#pragma once

#include "session.hpp"
#include "folders.hpp"
#include <optional>
#include <vector>

namespace bm {

enum class DialogKind { None, Search, Record, Replay, Speed, Confirm, Error, Folders };

struct DialogResult {
    DialogKind kind = DialogKind::None;
    bool accepted = false;
    std::wstring code;
    unsigned short port = 11111;
    std::filesystem::path path;
    double rate = 1;
    Folders folders;
    bool openReplay = false;
    bool settings = false;
};

class Dialogs {
public:
    Dialogs();
    ~Dialogs();
    Dialogs(const Dialogs&) = delete;
    Dialogs& operator=(const Dialogs&) = delete;

    void init(HWND window, bool offline, const Folders& folders);
    void open(DialogKind kind, const Session& app, std::wstring message = {},
              std::vector<std::wstring> subscribed = {});
    void draw(ID2D1RenderTarget* target, IDWriteFactory* write, D2D1_RECT_F bounds);
    [[nodiscard]] bool active() const;
    [[nodiscard]] DialogKind kind() const;
    std::optional<LRESULT> handle(HWND window, UINT msg, WPARAM wp, LPARAM lp, float dpi);
    std::optional<DialogResult> take();
    void reset();
    void setFolders(const Folders& folders);
    static int selfTest();
    static int liveTest();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bm
