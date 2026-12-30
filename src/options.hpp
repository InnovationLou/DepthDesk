#pragma once

#include "dialogs.hpp"
#include "recording.hpp"
#include <filesystem>
#include <string_view>
#include <vector>

namespace bm {

inline constexpr UINT previewWidth = 1440, previewHeight = 938;

struct Options {
    std::filesystem::path profile, snapshot;
    std::vector<std::filesystem::path> replay;
    ReplayWindow inspect;
    DialogKind panel = DialogKind::None;
    int x = -1, y = -1, cycle = 0;
    bool smoke = false, persist = true, flat = false, empty = false, timing = false;

    bool offline() const { return smoke || !snapshot.empty(); }

    bool parse(int argc, wchar_t** argv) {
        auto number = [](const wchar_t* arg, int low, int high, int& output) {
            wchar_t* end = nullptr;
            const long value = std::wcstol(arg, &end, 10);
            if (arg == end || *end || value < low || value > high) return false;
            output = static_cast<int>(value);
            return true;
        };
        for (int i = 1; i < argc; ++i) {
            std::wstring_view flag(argv[i]);
            if (flag == L"--snapshot" && i+1 < argc && *argv[i+1]) snapshot = argv[++i];
            else if (flag == L"--profile" && i+1 < argc && *argv[i+1]) profile = std::filesystem::absolute(argv[++i]);
            else if (flag == L"--no-persist") persist = false;
            else if (flag == L"--smoke-test") smoke = true;
            else if (flag == L"--replay") {
                if (++i >= argc || !recording::isRecordingPath(argv[i])) return false;
                replay.emplace_back(argv[i]);
            }
            else if (flag == L"--timing") timing = true;
            else if (flag == L"--2d") flat = true;
            else if (flag == L"--focus-ns" && i+1 < argc) {
                if (!number(argv[++i], 0, Column::durationNs-1, inspect.focusNs)) return false;
            }
            else if (flag == L"--inspect" && i+2 < argc) {
                if (!number(argv[++i], 0, 3999999, inspect.first) ||
                    !number(argv[++i], inspect.first, 3999999, inspect.last) ||
                    inspect.last - inspect.first >= Market::capacity) return false;
            }
            else if (flag == L"--empty") empty = true;
            else if (flag == L"--hover" && i+2 < argc) {
                if (!number(argv[++i], 0, previewWidth-1, x) || !number(argv[++i], 0, previewHeight-1, y)) return false;
                if (i+1 < argc && !std::wstring_view(argv[i+1]).starts_with(L"--") &&
                    !number(argv[++i], -32768, 32767, cycle)) return false;
            } else {
                if (flag == L"--dialog" && i+1 < argc) flag = argv[++i];
                else if (flag.starts_with(L"--")) flag.remove_prefix(2);
                else return false;
                if (flag == L"search") panel = DialogKind::Search;
                else if (flag == L"record") panel = DialogKind::Record;
                else if (flag == L"open" || flag == L"replay") panel = DialogKind::Replay;
                else if (flag == L"speed") panel = DialogKind::Speed;
                else if (flag == L"confirm") panel = DialogKind::Confirm;
                else if (flag == L"error") panel = DialogKind::Error;
                else if (flag == L"folders") panel = DialogKind::Folders;
                else return false;
            }
        }
        if (timing && (snapshot.empty() || replay.empty() || panel != DialogKind::None)) return false;
        if (offline()) persist = false;
        if (smoke && (!snapshot.empty() || !replay.empty() || flat)) return false;
        if (empty && !replay.empty()) return false;
        if (inspect.enabled() && replay.size() != 1) return false;
        if (inspect.focusNs >= 0 && !inspect.enabled()) return false;
        return !snapshot.empty() || (!empty && panel == DialogKind::None && x == -1);
    }
};

} // namespace bm
