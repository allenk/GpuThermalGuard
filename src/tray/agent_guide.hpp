#pragma once

#include <filesystem>
#include <string>
#include <string_view>

// gtg-mcp.exe beside GTG, and the guide to setting it up that GTG keeps there.
namespace gtg::tray {

// Where the program an agent starts belongs: beside this one. Empty when this
// program's own path cannot be told.
[[nodiscard]] std::filesystem::path AgentProgram();

enum class GuideFile {
    Current,  // already there, the same text
    Written,
    Failed,
};

// Writes `text` as the guide in `folder` unless it is there already. GTG runs
// elevated and other programs may be able to write to the folder: a link under
// the guide's name is replaced and never followed, and only a file that did not
// exist before is written to.
[[nodiscard]] GuideFile WriteAgentGuide(const std::filesystem::path& folder, std::string_view text,
                                        unsigned long& error) noexcept;

// At start: the guide of this version, if gtg-mcp.exe is here. A failure is a
// line in the log and nothing else.
void KeepAgentGuide(std::string_view version) noexcept;

}  // namespace gtg::tray