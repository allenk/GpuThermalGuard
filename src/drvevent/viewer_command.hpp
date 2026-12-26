#pragma once

#include <windows.h>

#include <cstdint>
#include <format>
#include <string>

// How Event Viewer is asked for the records around an alert.
namespace gtg::drvevent {

// "2026-12-10T08:11:11.000Z", the form the event log compares times in.
[[nodiscard]] inline std::wstring UtcText(const std::int64_t unix_ms) {
    const std::int64_t ticks = unix_ms * 10'000 + 116'444'736'000'000'000;
    const FILETIME file{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
    SYSTEMTIME at{};
    (void)FileTimeToSystemTime(&file, &at);
    return std::format(L"{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z", at.wYear, at.wMonth, at.wDay,
                       at.wHour, at.wMinute, at.wSecond, at.wMilliseconds);
}

// Plain XPath: Event Viewer calls a filter with `<` written as an XML entity a
// query error.
[[nodiscard]] inline std::wstring Within(const std::int64_t from_ms, const std::int64_t to_ms) {
    return std::format(L"TimeCreated[@SystemTime>='{}' and @SystemTime<='{}']", UtcText(from_ms),
                       UtcText(to_ms));
}

// The GPU driver, Windows' own report of a recovered one, hardware errors, and
// what Windows writes at the start after a crash.
[[nodiscard]] inline std::wstring ViewerFilter(const std::int64_t from_ms,
                                               const std::int64_t to_ms) {
    return std::format(
        L"*[System[(Provider[@Name='nvlddmkm' or @Name='Display' or "
        L"@Name='Microsoft-Windows-WHEA-Logger' or "
        L"@Name='Microsoft-Windows-WER-SystemErrorReporting'] or "
        L"(Provider[@Name='Microsoft-Windows-Kernel-Power'] and EventID=41)) and {}]]",
        Within(from_ms, to_ms));
}

// The console itself with the Event Viewer in it: eventvwr.exe starts the same,
// and a program named by its full path needs no file association.
[[nodiscard]] inline std::wstring ViewerCommand(const std::wstring& system_directory,
                                                const std::int64_t from_ms,
                                                const std::int64_t to_ms) {
    return std::format(L"\"{0}\\mmc.exe\" \"{0}\\eventvwr.msc\" /c:System /f:\"{1}\"",
                       system_directory, ViewerFilter(from_ms, to_ms));
}

}  // namespace gtg::drvevent
