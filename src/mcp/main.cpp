// gtg-mcp.exe: lets an agent use GPU Thermal Guard.
//
// The agent starts it with ordinary rights and speaks MCP over stdin and
// stdout; it asks GTG over a local pipe. It holds no state worth keeping: what
// a trial is and when it ends is GTG's to know, so this program may be ended at
// any moment.

#include <windows.h>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gtg_version.h"
#include "mcp/session.hpp"
#include "mcp/setup.hpp"
#include "mcp/tools.hpp"
#include "update/preconditions.hpp"

namespace {

using gtg::mcp::Session;
using gtg::mcp::Surroundings;
using gtg::mcp::Tool;
using gtg::mcp::Tools;

enum ExitCode : int {
    kOk = 0,
    kToolFailed = 1,
    kUsage = 2,
    kClientGone = 3,
};

constexpr std::string_view kHelp =
    "gtg-mcp: lets an agent use GPU Thermal Guard (GTG).\n"
    "\n"
    "  gtg-mcp                            an MCP server on stdin and stdout; name this\n"
    "                                     program in your MCP client, without arguments\n"
    "  gtg-mcp --json <tool> [name=value ...]\n"
    "                                     runs one tool and prints its JSON answer\n"
    "  gtg-mcp --list                     the tools and their arguments\n"
    "  gtg-mcp --setup                    how to set it up, for the agent that does it\n"
    "  gtg-mcp --version\n"
    "\n"
    "What a tool may do is set in GTG's own window: tray icon menu > Agent access.\n";

std::string Version() {
    constexpr std::wstring_view version = GTG_VERSION_DISPLAY;
    std::string text;
    for (const wchar_t c : version)
        text.push_back(static_cast<char>(c));
    return text;
}

bool Send(const DWORD stream, const std::string_view text) {
    const HANDLE handle = GetStdHandle(stream);
    std::size_t sent = 0;
    while (sent < text.size()) {
        DWORD wrote = 0;
        if (!WriteFile(handle, text.data() + sent, static_cast<DWORD>(text.size() - sent), &wrote,
                       nullptr) ||
            wrote == 0) {
            return false;
        }
        sent += wrote;
    }
    return true;
}

// For a reader at a console too, whose code page may be any.
bool SendText(const std::string_view utf8) {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (!GetConsoleMode(out, &mode)) return Send(STD_OUTPUT_HANDLE, utf8);

    const int size = static_cast<int>(utf8.size());
    std::wstring text(
        static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, utf8.data(), size, nullptr, 0)),
        L'\0');
    (void)MultiByteToWideChar(CP_UTF8, 0, utf8.data(), size, text.data(),
                              static_cast<int>(text.size()));
    DWORD wrote = 0;
    return WriteConsoleW(out, text.data(), static_cast<DWORD>(text.size()), &wrote, nullptr) !=
           FALSE;
}

int PrintGuide() {
    std::wstring path(32'768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));

    std::wstring gtg = gtg::mcp::kGtgProgramName;
#ifdef GTG_MCP_UNDER_TEST
    // The build the tests run looks for their stand-in, never for a real GTG.
    wchar_t name[256]{};
    (void)GetEnvironmentVariableW(L"GTG_MCP_TEST_PROGRAM", name, 256);
    gtg = name;
#endif
    const std::string text =
        gtg::mcp::SetupText(path, gtg::mcp::RunningProgram(gtg.c_str()), Version());
    return SendText(text) ? kOk : kClientGone;
}

Surroundings RealOnes() {
    Surroundings surroundings;
    surroundings.gtg_runs = gtg::mcp::GtgProcessRuns;
    surroundings.event_log = gtg::drvevent::SystemWevtApi();
    surroundings.version = Version();
    surroundings.update_runs = [] {
        return gtg::update::UpdateRunning();
    };
#ifdef GTG_MCP_UNDER_TEST
    // The build the tests run talks to their stand-in for GTG, and waits for
    // their stand-in for its update. The one that ships has no way to be
    // pointed at either.
    wchar_t text[256]{};
    if (GetEnvironmentVariableW(L"GTG_MCP_TEST_PIPE", text, 256) != 0) {
        surroundings.pipe.name = text;
        surroundings.pipe.administrators_own = false;
        std::wstring update;
        if (GetEnvironmentVariableW(L"GTG_MCP_TEST_UPDATE", text, 256) != 0) update = text;
        surroundings.update_runs = [update] {
            return !update.empty() && gtg::update::UpdateRunning(update.c_str());
        };
        if (GetEnvironmentVariableW(L"GTG_MCP_TEST_PROGRAM", text, 256) != 0) {
            surroundings.gtg_runs = [program = std::wstring(text)] {
                return gtg::mcp::ProgramRuns(program.c_str());
            };
        }
    }
#endif
    return surroundings;
}

int Serve() {
    const Tools tools(RealOnes());
    Session session(tools, Version(), [](const std::string_view message) {
        std::string line(message);
        line.push_back('\n');
        // Nobody reads any more; nobody can be told either.
        if (!Send(STD_OUTPUT_HANDLE, line)) ExitProcess(kClientGone);
    });

    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    std::vector<char> block(64 * 1024);
    std::string line;
    bool overlong = false;
    DWORD read = 0;
    while (ReadFile(in, block.data(), static_cast<DWORD>(block.size()), &read, nullptr) &&
           read != 0) {
        std::string_view rest(block.data(), read);
        while (!rest.empty()) {
            const std::size_t end = rest.find('\n');
            const std::string_view part = rest.substr(0, end);
            if (!overlong && line.size() + part.size() > gtg::mcp::kLongestLine) {
                overlong = true;
                line = {};
            }
            if (!overlong) line += part;
            if (end == std::string_view::npos) break;

            rest.remove_prefix(end + 1);
            if (overlong) {
                session.HandleOverlong();
            } else {
                session.Handle(line);
            }
            overlong = false;
            line.clear();
        }
    }

    // The client has gone. A question GTG has not answered yet is not waited
    // for; whatever it does to the card, GTG finishes and ends by itself.
    if (!session.Finish(std::chrono::milliseconds(300))) ExitProcess(kOk);
    return kOk;
}

// "name=value" pairs as the JSON object a client would send.
std::optional<std::string> Arguments(const int count, char** given) {
    std::string out = "{";
    for (int i = 0; i < count; ++i) {
        const std::string_view pair = given[i];
        const std::size_t equals = pair.find('=');
        if (equals == 0 || equals == std::string_view::npos) return std::nullopt;
        const std::string_view value = pair.substr(equals + 1);
        std::int64_t number = 0;
        const auto [end, error] =
            std::from_chars(value.data(), value.data() + value.size(), number);
        const bool is_number = error == std::errc{} && end == value.data() + value.size();
        if (!is_number && value != "true" && value != "false") return std::nullopt;

        if (out.size() > 1) out.push_back(',');
        out += gtg::update::json::Quote(pair.substr(0, equals));
        out.push_back(':');
        out += is_number ? std::to_string(number) : std::string(value);
    }
    out.push_back('}');
    return out;
}

int CallOnce(const int count, char** given) {
    const Tool* tool = count > 0 ? Tools::Find(given[0]) : nullptr;
    const auto arguments = tool != nullptr ? Arguments(count - 1, given + 1) : std::nullopt;
    const auto parsed =
        arguments ? gtg::update::json::Parse(*arguments) : gtg::update::json::ParseResult{};
    if (!parsed.value) {
        (void)Send(STD_ERROR_HANDLE, kHelp);
        return kUsage;
    }
    const auto result = Tools(RealOnes()).Call(*tool, &*parsed.value, {});
    if (!Send(STD_OUTPUT_HANDLE, result.json + "\n")) return kClientGone;
    return result.error ? kToolFailed : kOk;
}

}  // namespace

int main(const int argc, char** argv) {
    // Every library this program loads by name is Windows' or the driver's.
    (void)SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

    const std::string_view mode = argc > 1 ? argv[1] : "";
    if (mode == "--json") return CallOnce(argc - 2, argv + 2);
    if (mode == "--version") return Send(STD_OUTPUT_HANDLE, Version() + "\n") ? kOk : kClientGone;
    if (mode == "--list") {
        std::string list;
        for (const Tool& tool : Tools::All())
            list += Tools::Definition(tool) + "\n";
        return Send(STD_OUTPUT_HANDLE, list) ? kOk : kClientGone;
    }
    if (mode == "--setup") return PrintGuide();
    if (mode == "--help") return Send(STD_OUTPUT_HANDLE, kHelp) ? kOk : kClientGone;
    if (!mode.empty()) {
        (void)Send(STD_ERROR_HANDLE, kHelp);
        return kUsage;
    }

    // Started by hand: a person at a console, not a client at a pipe.
    if (GetFileType(GetStdHandle(STD_INPUT_HANDLE)) == FILE_TYPE_CHAR) {
        (void)Send(STD_ERROR_HANDLE, kHelp);
        return kUsage;
    }
    return Serve();
}
