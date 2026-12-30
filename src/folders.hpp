#pragma once

#include <windows.h>
#include <shlobj.h>

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace bm {

struct Folders {
    std::filesystem::path recording, replay;
    bool autoRecord = false;
};

namespace folder_detail {
namespace fs = std::filesystem;

inline fs::path known(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    auto hr = SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &raw);
    if (FAILED(hr)) throw std::runtime_error("无法取得 Windows 用户目录");
    fs::path result(raw);
    CoTaskMemFree(raw);
    return result;
}

inline fs::path checked(const fs::path& value) {
    if (!value.is_absolute() || value.native().find_first_of(L"\r\n\t\"*?<>|") != std::wstring::npos ||
        value.native().find(L'\0') != std::wstring::npos)
        throw std::runtime_error("请输入完整的目录路径，例如 D:\\行情\\录制");
    return value.lexically_normal();
}

inline void ensure(const fs::path& folder, const char* message) {
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (ec || !fs::is_directory(folder, ec)) throw std::runtime_error(message);
}

inline std::string encode(const fs::path& p) {
    const auto bytes = p.u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}
inline fs::path decode(const std::string& text) {
    if (text.empty() || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
            static_cast<int>(text.size()), nullptr, 0))
        throw std::runtime_error("目录配置不是有效的 UTF-8 文本");
    return checked(fs::path(std::u8string(text.begin(), text.end())));
}
} // namespace folder_detail

inline Folders defaultFolders() {
    const auto folder = folder_detail::known(FOLDERID_Documents) / L"DepthDesk" / L"Recordings";
    return {folder, folder};
}

inline std::filesystem::path folderSettingsPath() {
    return folder_detail::known(FOLDERID_LocalAppData) / L"DepthDesk" / L"folders.txt";
}

// A missing configuration is normal on first launch. Do not touch configured
// network drives while restoring tabs, or silently replace a damaged config.
inline Folders loadFolders(const std::filesystem::path& file = folderSettingsPath()) {
    std::error_code ec;
    if (!std::filesystem::exists(file, ec) && !ec) return defaultFolders();
    if (ec || std::filesystem::file_size(file, ec) > 256 * 1024 || ec)
        throw std::runtime_error("无法读取目录配置，请检查目录设置");
    std::ifstream in(file, std::ios::binary);
    std::string header, recording, replay;
    if (!std::getline(in, header) || header != "DepthDesk folders 1" ||
        !std::getline(in, recording) || !std::getline(in, replay))
        throw std::runtime_error("目录配置不完整，请重新设置");
    // Older profiles end after the two paths. Only an explicit opt-in enables writes.
    std::string option;
    const bool enabled = std::getline(in, option) && option == "autoRecord=1";
    return {folder_detail::decode(recording), folder_detail::decode(replay), enabled};
}

// Switching recording off must also work with an unavailable recording drive.
inline void writeFolderPreferences(const Folders& folders, const std::filesystem::path& file) {
    using namespace folder_detail;
    const auto recording = checked(folders.recording), replay = checked(folders.replay);
    ensure(file.parent_path(), "无法创建用户配置目录");
    const std::string bytes = "DepthDesk folders 1\n" + encode(recording) + "\n" + encode(replay) +
                              (folders.autoRecord ? "\nautoRecord=1\n" : "\nautoRecord=0\n");
    // The temporary lives beside the destination, so both paths change as one.
    auto tmp = file;
    tmp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64()) + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) throw std::runtime_error("无法写入目录配置");
    DWORD written = 0;
    const bool ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)
                    && written == bytes.size() && FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        throw std::runtime_error("保存目录设置失败，原配置已保留");
    }
}

inline void saveFolders(const Folders& folders,
                        const std::filesystem::path& file = folderSettingsPath()) {
    using namespace folder_detail;
    const auto recording = checked(folders.recording), replay = checked(folders.replay);
    ensure(recording, "无法使用录制目录，请检查路径与访问权限");
    ensure(replay, "无法使用回放目录，请检查路径与访问权限");
    writeFolderPreferences(folders, file);
}

} // namespace bm
