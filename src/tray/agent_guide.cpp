#include "tray/agent_guide.hpp"

#include <windows.h>

#include <format>
#include <system_error>

#include "agent/guide.hpp"
#include "logging/logger.hpp"

namespace gtg::tray {
namespace {

// Whether the guide there says exactly `text`. A link under its name is not
// the guide, whatever it leads to.
bool Same(const std::wstring& file, const std::string_view text) {
    const HANDLE handle = CreateFileW(
        file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;

    BY_HANDLE_FILE_INFORMATION info{};
    bool same = GetFileInformationByHandle(handle, &info) != FALSE &&
                (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                info.nFileSizeHigh == 0 && info.nFileSizeLow == text.size();
    if (same) {
        std::string there(text.size(), '\0');
        DWORD read = 0;
        same = ReadFile(handle, there.data(), static_cast<DWORD>(there.size()), &read, nullptr) !=
                   FALSE &&
               read == there.size() && there == text;
    }
    CloseHandle(handle);
    return same;
}

}  // namespace

std::filesystem::path AgentProgram() {
    std::wstring path(32'768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    path.resize(length < path.size() ? length : 0);
    if (path.empty()) return {};
    return std::filesystem::path(path).parent_path() / agent::kAgentProgramName;
}

GuideFile WriteAgentGuide(const std::filesystem::path& folder, const std::string_view text,
                          unsigned long& error) noexcept {
    error = ERROR_SUCCESS;
    try {
        const std::wstring file = (folder / agent::kGuideFileName).wstring();
        if (Same(file, text)) return GuideFile::Current;

        // Deleting takes the name away, and with it a link somebody put there;
        // CREATE_NEW then opens nothing that already exists.
        const std::wstring fresh = file + L".new";
        (void)DeleteFileW(fresh.c_str());
        const HANDLE handle = CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                          FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            error = GetLastError();
            return GuideFile::Failed;
        }
        DWORD written = 0;
        const bool whole = WriteFile(handle, text.data(), static_cast<DWORD>(text.size()), &written,
                                     nullptr) != FALSE &&
                           written == text.size();
        if (!whole) error = GetLastError();
        CloseHandle(handle);

        // A rename replaces the name, not what a link under it leads to.
        if (whole && MoveFileExW(fresh.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            return GuideFile::Written;
        }
        if (whole) error = GetLastError();
        (void)DeleteFileW(fresh.c_str());
    } catch (...) {
        error = ERROR_NOT_ENOUGH_MEMORY;
    }
    return GuideFile::Failed;
}

void KeepAgentGuide(const std::string_view version) noexcept {
    try {
        const std::filesystem::path program = AgentProgram();
        std::error_code ignored;
        if (program.empty() || !std::filesystem::exists(program, ignored)) return;

        unsigned long error = 0;
        const std::string text = agent::GuideText(agent::Utf8(program.wstring()), version);
        const GuideFile result = WriteAgentGuide(program.parent_path(), text, error);
        if (result == GuideFile::Failed) {
            logging::Warning(std::format(L"agent access: {} could not be written; win32={}",
                                         agent::kGuideFileName, error));
        } else if (result == GuideFile::Written) {
            logging::Info(std::format(L"agent access: {} written", agent::kGuideFileName));
        }
    } catch (...) {
        (void)logging::TryWarning(L"agent access: the guide could not be made");
    }
}

}  // namespace gtg::tray