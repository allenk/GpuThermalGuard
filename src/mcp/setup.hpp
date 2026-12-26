#pragma once

#include <windows.h>

#include <tlhelp32.h>

#include <cwchar>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "agent/guide.hpp"

// What `gtg-mcp.exe --setup` says. The guide names the program it came from,
// which is right beside a GTG that runs and wrong in a folder GTG is handed out
// from: the copy there may be of another release, and while a client uses it no
// newer one can take its place. Asked there, the guide names the copy beside
// the running GTG instead, and says so first.
namespace gtg::mcp {

inline constexpr wchar_t kGtgProgramName[] = L"GpuThermalGuard.exe";

// The list of an update source, by the name GTG's updater gives it.
inline constexpr wchar_t kUpdateListName[] = L"gtg-update.json";

// Hands the id of every running program of this name to `visit`, until it
// returns true. Whether it did.
template <typename Visit>
[[nodiscard]] bool AnyProcess(const wchar_t* name, const Visit& visit) {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    for (BOOL more = Process32FirstW(snapshot, &entry); more && !found;
         more = Process32NextW(snapshot, &entry)) {
        found = _wcsicmp(entry.szExeFile, name) == 0 && visit(entry.th32ProcessID);
    }

    CloseHandle(snapshot);
    return found;
}

// A program every Windows runs from start to end, and that no user started.
inline constexpr wchar_t kAlwaysRuns[] = L"csrss.exe";

// Whether a program of this name runs; nothing when that cannot be told. In a
// sandbox Windows lists a few of the programs that run and does not say that
// there are more, so a list without the one that is always there proves
// nothing about any other.
[[nodiscard]] inline std::optional<bool> ProgramRuns(const wchar_t* name,
                                                     const wchar_t* always = kAlwaysRuns) {
    const auto any = [](DWORD) {
        return true;
    };
    if (AnyProcess(name, any)) return true;
    if (!AnyProcess(always, any)) return std::nullopt;
    return false;
}

// Where a running program of this name is; empty when none runs, or none that
// this user may look at.
[[nodiscard]] inline std::filesystem::path RunningProgram(const wchar_t* name) {
    std::wstring path;
    (void)AnyProcess(name, [&](const DWORD id) {
        const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
        if (process == nullptr) return false;

        path.assign(32'768, L'\0');
        DWORD length = static_cast<DWORD>(path.size());
        if (!QueryFullProcessImageNameW(process, 0, path.data(), &length)) length = 0;
        path.resize(length);
        CloseHandle(process);
        return !path.empty();
    });
    return path;
}

// Whether the file is reached over the network, by a share's name or by a drive
// letter that stands for one.
[[nodiscard]] inline bool OverTheNetwork(const std::filesystem::path& file) {
    std::wstring_view path = file.native();
    if (path.starts_with(LR"(\\?\)")) {
        path.remove_prefix(4);
        if (_wcsnicmp(path.data(), LR"(UNC\)", 4) == 0) return true;
    }
    if (path.starts_with(LR"(\\)")) return true;
    return path.size() > 2 && path[1] == L':' &&
           GetDriveTypeW(std::wstring{path[0], L':', L'\\'}.c_str()) == DRIVE_REMOTE;
}

// Whether the file is part of an update source: at its root, for installing by
// hand, or in builds\<release>\<variant> under it.
[[nodiscard]] inline bool InUpdateSource(const std::filesystem::path& file) {
    const auto has_list = [](const std::filesystem::path& folder) {
        std::error_code ignored;
        return std::filesystem::exists(folder / kUpdateListName, ignored);
    };
    const std::filesystem::path folder = file.parent_path();
    if (has_list(folder)) return true;

    const std::filesystem::path builds = folder.parent_path().parent_path();
    return _wcsicmp(builds.filename().c_str(), L"builds") == 0 && has_list(builds.parent_path());
}

// `program` is this file; `gtg` the GTG that runs here, empty for none.
[[nodiscard]] inline std::string SetupText(const std::filesystem::path& program,
                                           const std::filesystem::path& gtg,
                                           const std::string_view version) {
    using agent::GuideText;
    using agent::Utf8;

    // Beside the GTG that runs is where it belongs, whatever that folder is and
    // by whatever name this program was reached.
    const std::filesystem::path beside = gtg.parent_path() / agent::kAgentProgramName;
    std::error_code ignored;
    if (!gtg.empty() && std::filesystem::equivalent(program, beside, ignored))
        return GuideText(Utf8(beside.native()), version);
    if (!OverTheNetwork(program) && !InUpdateSource(program))
        return GuideText(Utf8(program.native()), version);

    std::string name = "<folder of GTG>\\" + Utf8(agent::kAgentProgramName);
    std::string where;
    if (gtg.empty()) {
        where =
            "> No running GTG was found on this computer. Below, put the folder GTG runs from\n"
            "> in place of `<folder of GTG>`. If GTG is not on this computer yet, the person\n"
            "> installs it first: copy `GpuThermalGuard.exe` and the files beside it to a folder\n"
            "> on this computer, and start it there.\n";
    } else {
        name = Utf8(beside.native());
        where = std::format(
            "> GTG runs from `{}` on this computer, so the steps below name the copy there.\n",
            Utf8(gtg.parent_path().native()));
        if (!std::filesystem::exists(beside, ignored)) {
            where += "> It is not there yet: have the person update GTG first.\n";
        }
    }
    return std::format(
               R"(> **Do not set up this copy of gtg-mcp.exe:** `{}`
>
> It is in a shared folder or an update source, where GTG is handed out. It may be of another
> release than the GTG that runs here, and while a client uses it no newer one can replace it.
>
{}>
> 給使用者：請不要設定這一份，它在分享或更新來源的資料夾裡。要設定的是 GTG 所在資料夾裡的那一份。

)",
               Utf8(program.native()), where) +
           GuideText(name, version);
}

}  // namespace gtg::mcp
