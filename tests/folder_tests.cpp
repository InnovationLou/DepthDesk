#include "folders.hpp"

#include <iostream>

namespace fs = std::filesystem;

static void check(bool valid) {
    if (!valid) throw std::runtime_error("folder setting assertion failed");
}
template<class F> static void rejected(F f) {
    try { f(); } catch (const std::runtime_error&) { return; }
    throw std::runtime_error("bad path accepted");
}

int main() try {
    const auto dir = fs::temp_directory_path() / (L"DepthDesk 目录测试 " +
                        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    check(fs::create_directory(dir));
    struct Cleanup {
        fs::path dir;
        ~Cleanup() { std::error_code ec; fs::remove_all(dir, ec); }
    } cleanup{dir};
    const auto file = dir / L"配置" / L"folders.txt";
    const auto first = bm::loadFolders(file);
    check(!first.autoRecord && first.recording == first.replay && !fs::exists(file.parent_path()));
    fs::create_directory(file.parent_path());
    const auto legacy = bm::folder_detail::encode(dir);
    std::ofstream(file, std::ios::binary) << "DepthDesk folders 1\n" << legacy << "\n" << legacy << "\n";
    check(!bm::loadFolders(file).autoRecord);
    bm::writeFolderPreferences({dir / L"新录制", dir / L"回放", true}, file);
    check(bm::loadFolders(file).autoRecord && !fs::exists(dir / L"新录制"));
    const bm::Folders split{dir / L"实录 01", dir / L"行情" / L"自备 CSV"};
    bm::saveFolders(split, file);
    const auto restored = bm::loadFolders(file);
    check(!restored.autoRecord && restored.recording == split.recording && restored.replay == split.replay);
    check(fs::is_directory(split.recording) && fs::is_directory(split.replay));
    rejected([&] { bm::saveFolders({L"relative", split.replay}, file); });
    rejected([&] { bm::saveFolders({split.recording, file}, file); });
    rejected([&] { bm::saveFolders({split.recording, {}}, file); });
    check(bm::loadFolders(file).replay == split.replay);
    bm::saveFolders({split.replay, split.replay}, file);
    check(bm::loadFolders(file).recording == split.replay);
    std::ofstream(file, std::ios::binary) << "DepthDesk folders 1\n";
    rejected([&] { (void)bm::loadFolders(file); });
    std::cout << "Separate paths, Unicode, default, update and failure recovery passed.\n";
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
