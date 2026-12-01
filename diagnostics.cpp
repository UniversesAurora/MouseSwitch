#include "diagnostics.hpp"

#include <windows.h>
#include <shlobj.h>
#include <cstdio>
#include <memory>
#include <string>

namespace {

constexpr LONGLONG maxLogBytes = 512 * 1024;

std::wstring LogPath() {
    PWSTR path = nullptr;
    const auto result = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> resolved(path, CoTaskMemFree);
    if (FAILED(result)) return {};
    std::wstring directory(resolved.get());
    directory += L"\\MouseSwitch";
    if (!CreateDirectoryW(directory.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
    const auto attributes = GetFileAttributesW(directory.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return {};
    return directory + L"\\MouseSwitch.log";
}

HANDLE OpenLog(const std::wstring& path, BY_HANDLE_FILE_INFORMATION& info) {
    const auto file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return file;
    if (GetFileInformationByHandle(file, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        info.nNumberOfLinks == 1) return file;
    CloseHandle(file);
    return INVALID_HANDLE_VALUE;
}

void WriteLog(const std::wstring& path, std::wstring_view message) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t timestamp[40]{};
    swprintf_s(timestamp, L"%04hu-%02hu-%02hu %02hu:%02hu:%02hu.%03hu  ",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    std::wstring line(timestamp);
    for (const auto character : message.substr(0, 8192))
        line += character < L' ' ? L' ' : character;
    line += L"\r\n";
    const auto length = static_cast<int>(line.size());
    const auto bytes = WideCharToMultiByte(CP_UTF8, 0, line.data(), length, nullptr, 0, nullptr, nullptr);
    if (!bytes) return;
    std::string utf8(bytes, '\0');
    if (!WideCharToMultiByte(CP_UTF8, 0, line.data(), length, utf8.data(), bytes, nullptr, nullptr)) return;

    BY_HANDLE_FILE_INFORMATION info{};
    auto file = OpenLog(path, info);
    if (file == INVALID_HANDLE_VALUE) return;
    if (info.nFileSizeHigh || info.nFileSizeLow + static_cast<LONGLONG>(bytes) > maxLogBytes) {
        CloseHandle(file);
        if (!MoveFileExW(path.c_str(), (path + L".1").c_str(), MOVEFILE_REPLACE_EXISTING)) return;
        file = OpenLog(path, info);
        if (file == INVALID_HANDLE_VALUE) return;
    }
    DWORD written = 0;
    WriteFile(file, utf8.data(), static_cast<DWORD>(bytes), &written, nullptr);
    CloseHandle(file);
}

} // namespace

void LogEvent(std::wstring_view message) noexcept {
    try {
        static const auto path = LogPath();
        if (!path.empty()) WriteLog(path, message);
    } catch (...) {
        // A diagnostic write must never interrupt device or rule handling.
    }
}
