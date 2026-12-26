#pragma once

#include <windows.h>

#include <format>
#include <string>
#include <string_view>

#include "agent/json_out.hpp"

// How to set up gtg-mcp.exe, for the agent that does it and for the person it
// asks. One text for the file beside GTG, for `gtg-mcp.exe --setup` and for the
// button on the Agent access page, so they cannot say different things.
namespace gtg::agent {

inline constexpr wchar_t kGuideFileName[] = L"gtg-mcp-README.md";
inline constexpr wchar_t kAgentProgramName[] = L"gtg-mcp.exe";

[[nodiscard]] inline std::string Utf8(const std::wstring_view text) {
    const int length = static_cast<int>(text.size());
    std::string out;
    out.resize(static_cast<std::size_t>(
        WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0, nullptr, nullptr)));
    (void)WideCharToMultiByte(CP_UTF8, 0, text.data(), length, out.data(),
                              static_cast<int>(out.size()), nullptr, nullptr);
    return out;
}

// `program` is the full path of gtg-mcp.exe on this machine, `version` GTG's.
// Both in UTF-8, as the text is.
[[nodiscard]] inline std::string GuideText(const std::string_view program,
                                           const std::string_view version) {
    std::string quoted;
    json::AppendText(quoted, program);
    return std::format(
        R"(# gtg-mcp.exe {0}: GPU Thermal Guard for AI agents

GPU Thermal Guard (GTG) protects this machine's NVIDIA GPU from overheating. `gtg-mcp.exe` is an MCP
server that lets an agent read GTG and, as far as the person allows, tune the card with it.

GTG writes this file itself and writes it again when it changes, so do not edit it.

## For the agent: setting it up

1. Show the person what you will add to your client's MCP configuration. Add it when they agree.
2. The server is this program. It speaks MCP over stdio and takes no arguments:

   ```text
   {1}
   ```

   In a client that keeps its servers in JSON, the entry usually looks like this:

   ```json
   {{
     "mcpServers": {{
       "gtg": {{
         "command": {2},
         "args": []
       }}
     }}
   }}
   ```

   Register it for the user, not for one project, so that it is there wherever you work.
3. Name the program where it is. Do not copy it: an update of GTG replaces this file, not a copy.
4. Check it (in PowerShell, put `& ` in front):

   ```text
   "{1}" --json gtg_status
   ```

   | The answer has | It means |
   |---|---|
   | `"gtg":"running"` | everything works |
   | `"gtg":"not_opened_to_agents"` | the setup works; the person's ticks are missing, see below |
   | `"gtg":"not_running"` | GTG is closed; only the person can start it |

5. Reconnect to the server, then begin with `gtg_status`. A client that cannot use MCP can run every
   tool from a command line: `gtg-mcp.exe --list` shows them.

## For the person: what only you can do

An agent cannot give itself any permission. Right-click GTG's tray icon, open "Agent Access...",
tick what agents may do, and save. Anything you tick, any program running as you can then do.

## 給使用者：只有你能做的事

Agent 不能替自己開放任何權限。

1. 在系統匣的 GTG 圖示上按右鍵，選「Agent 存取...」。
2. 勾選你允許的事：讀取、調整功率（要填允許的範圍）、變更保護設定、解除鎖定。
3. 按「儲存」。取消勾選並儲存，就會立刻停用。

勾選的事，以你的帳號執行的任何程式都做得到，不只是 agent。GTG 的過熱保護照常運作，並且優先於 agent。

## After an update of GTG

`gtg-mcp.exe` is updated together with GTG. A client that is connected keeps the old one running,
which goes on working; reconnect to the server to get the new one. When the two differ, answers say
so in `versions`.
)",
        version, program, quoted);
}

}  // namespace gtg::agent