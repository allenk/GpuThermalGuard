#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "agent/json_out.hpp"
#include "update/json.hpp"

// The tool and GTG are updated together, but a client keeps the program it
// started, so the two that talk to each other can be of different releases.
// Protocol 1 lets them; the agent is told, so that somebody does something
// about it.
namespace gtg::mcp {

using Release = std::array<std::uint32_t, 3>;

// "1.3.16", and nothing else.
[[nodiscard]] inline std::optional<Release> ParseRelease(std::string_view text) {
    Release release{};
    for (std::size_t i = 0; i < release.size(); ++i) {
        const auto [end, error] =
            std::from_chars(text.data(), text.data() + text.size(), release[i]);
        if (error != std::errc{}) return std::nullopt;
        text.remove_prefix(static_cast<std::size_t>(end - text.data()));
        const bool last = i + 1 == release.size();
        if (last ? !text.empty() : !text.starts_with('.')) return std::nullopt;
        if (!last) text.remove_prefix(1);
    }
    return release;
}

// The release of the GTG that wrote `json`; empty when it does not say.
// 1.3.15 says it in its status only, as `version`.
[[nodiscard]] inline std::string GtgRelease(const std::string_view json) {
    constexpr update::json::Limits kLimits{256 * 1024, 32, 256 * 1024, 20'000};
    const auto parsed = update::json::Parse(json, kLimits);
    if (!parsed.value) return {};
    for (const std::string_view name : {"gtg_version", "version"}) {
        const update::json::Value* said = parsed.value->Find(name);
        if (said != nullptr && said->IsString()) return said->text;
    }
    return {};
}

// What to say about it, as JSON. Empty when they are the same or either is not
// a release this can compare.
[[nodiscard]] inline std::string VersionNotice(const std::string_view tool,
                                               const std::string_view gtg) {
    const auto ours = ParseRelease(tool);
    const auto theirs = ParseRelease(gtg);
    if (!ours || !theirs || *ours == *theirs) return {};

    const bool tool_older = *ours < *theirs;
    std::string out;
    agent::json::Object notice(out);
    notice.Text("tool", tool);
    notice.Text("gtg", gtg);
    notice.Text("older", tool_older ? "tool" : "gtg");
    notice.Text("message",
                tool_older
                    ? "GTG was updated and this gtg-mcp is the one from before. It still works. "
                      "Reconnect this MCP server in your client to get the new one; if that does "
                      "not help, the client runs a copy that is not in GTG's folder."
                    : "This gtg-mcp is newer than the running GTG, which may not know everything "
                      "it offers. Use the gtg-mcp.exe in the folder of the running GTG, or have "
                      "the person update GTG.");
    notice.Close();
    return out;
}

}  // namespace gtg::mcp