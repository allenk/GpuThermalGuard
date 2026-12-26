#include "tray/agent_dialog.hpp"

#include <cstring>
#include <filesystem>
#include <system_error>

#include "localization/localization.hpp"
#include "logging/logger.hpp"
#include "tray/agent_guide.hpp"
#include "tray/ui_theme.hpp"

namespace gtg::tray {
namespace {

std::wstring Text(const std::wstring_view zh, const std::wstring_view en) {
    return std::wstring(localization::Select(zh, en));
}

// UTF-8 as the clipboard's own text; nothing when there is no memory for it.
HGLOBAL ClipboardText(const std::string& utf8) {
    const int size = static_cast<int>(utf8.size()) + 1;  // with the end
    const int length = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), size, nullptr, 0);
    const HGLOBAL memory =
        length > 0 ? GlobalAlloc(GMEM_MOVEABLE, static_cast<SIZE_T>(length) * sizeof(wchar_t))
                   : nullptr;
    if (memory == nullptr) return nullptr;
    auto* to = static_cast<wchar_t*>(GlobalLock(memory));
    if (to == nullptr) {
        GlobalFree(memory);
        return nullptr;
    }
    (void)MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), size, to, length);
    GlobalUnlock(memory);
    return memory;
}

}  // namespace

LRESULT AgentDialog::OnInitDialog(UINT, WPARAM, LPARAM, BOOL&) {
    Localize();
    CheckDlgButton(IDC_AGENT_READ, current_.read ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(IDC_AGENT_TUNE, current_.tune ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(IDC_AGENT_PROTECT, current_.protect ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(IDC_AGENT_RELEASE, current_.release ? BST_CHECKED : BST_UNCHECKED);

    // The card's own range until the person has set one.
    const bool ranged = settings::IsValidAgentRange(current_.minimum_w, current_.maximum_w);
    const int minimum = ranged ? current_.minimum_w : shown_.minimum_w;
    const int maximum = ranged ? current_.maximum_w : shown_.maximum_w;
    if (minimum > 0) SetDlgItemInt(IDC_AGENT_MINIMUM, static_cast<UINT>(minimum), FALSE);
    if (maximum > 0) SetDlgItemInt(IDC_AGENT_MAXIMUM, static_cast<UINT>(maximum), FALSE);
    for (const int id : {IDC_AGENT_MINIMUM, IDC_AGENT_MAXIMUM})
        SendDlgItemMessageW(id, EM_LIMITTEXT, 5, 0);

    theme::AttachDialog(m_hWnd);
    theme::Repaint(m_hWnd);
    EnableRange();
    Note(StateNote());
    return TRUE;
}

void AgentDialog::Localize() {
    const auto set = [this](const int id, const std::wstring& text) {
        SetDlgItemTextW(id, text.c_str());
    };
    SetWindowTextW(Text(L"Agent 存取", L"Agent Access").c_str());
    set(IDC_AGENT_INTRO,
        Text(
            L"讓 AI agent 透過 MCP 使用 GTG。勾選的事，以你的帳號執行的任何程式都做得到，不只是 "
            L"agent。GTG 的過熱保護照常運作，並且優先於 agent；每一次變更都會寫進診斷記錄檔。",
            L"Let AI agents use GTG through MCP. Whatever you tick, any program running as you can "
            L"then do, not only the agent. Thermal protection keeps running and wins over the "
            L"agent, and every change is written to the diagnostic log."));
    set(IDC_AGENT_READ, Text(L"讀取：狀態、高負載的程式、配對主機、事件",
                             L"Read: status, the apps behind the load, paired hosts, events"));
    set(IDC_AGENT_TUNE,
        Text(L"調整功率：試用（最多 60 分鐘，時間到自動復原）與保存工作功率上限",
             L"Tune power: try a working limit (60 min at most, then undone) and save one"));
    set(IDC_AGENT_RANGE_LABEL, Text(L"允許的範圍", L"Allowed range"));
    set(IDC_AGENT_RANGE_TO, Text(L"到", L"to"));
    set(IDC_AGENT_RANGE_CARD,
        shown_.minimum_w > 0 && shown_.maximum_w > 0
            ? localization::Format(L"W（此 GPU：{} 到 {} W）", L"W (this GPU: {} to {} W)",
                                   shown_.minimum_w, shown_.maximum_w)
            : std::wstring(L"W"));
    set(IDC_AGENT_PROTECT,
        Text(L"變更保護設定：安全功率、觸發溫度、自動 Restore",
             L"Change protection: safe power, trigger temperature, Auto Restore"));
    set(IDC_AGENT_RELEASE,
        Text(
            L"解除鎖定：GPU 冷卻後按下 Restore（驅動重置後的鎖定只能由你解除）",
            L"Release a hold: press Restore once the GPU has cooled (never after a driver reset)"));

    const std::filesystem::path program = AgentProgram();
    std::error_code error;
    const bool there = !program.empty() && std::filesystem::exists(program, error);
    set(IDC_AGENT_PROGRAM_LABEL,
        there ? Text(L"在 MCP client 裡設定這個程式（stdio，不需要參數）：",
                     L"The program to name in your MCP client (stdio, no arguments):")
              : Text(L"MCP client 要用的程式不在 GTG 旁邊，請重新安裝：",
                     L"The program your MCP client needs is not beside GTG; install it again:"));
    set(IDC_AGENT_PROGRAM, program.wstring());
    set(IDC_AGENT_COPY_GUIDE, Text(L"複製安裝說明", L"Copy setup guide"));
    ::EnableWindow(GetDlgItem(IDC_AGENT_COPY_GUIDE), there);
    set(IDOK, Text(L"儲存", L"Save"));
    set(IDCANCEL, Text(L"取消", L"Cancel"));
}

std::wstring AgentDialog::StateNote() const {
    const bool any = current_.read || current_.tune || current_.protect || current_.release;
    if (!any) {
        return Text(L"目前全部關閉：沒有任何程式能透過這裡連到 GTG。",
                    L"Everything is off: no program can reach GTG this way.");
    }
    if (shown_.listening) {
        return Text(L"目前已開放。取消勾選並儲存後立即停用，進行中的試用也會結束。",
                    L"Open now. Untick and save to close it at once; a running trial ends too.");
    }
    if (shown_.problem == ERROR_ACCESS_DENIED || shown_.problem == ERROR_PIPE_BUSY) {
        return localization::Format(
            L"有其他程式先占用了 GTG 的 pipe 名稱，agent 連不上（Win32 {}）。GTG 會持續重試。",
            L"Another program holds GTG's pipe name, so agents cannot connect (Win32 {}). GTG "
            L"keeps trying.",
            shown_.problem);
    }
    if (shown_.problem != 0) {
        return localization::Format(L"無法開啟 pipe，agent 連不上（Win32 {}）。GTG 會持續重試。",
                                    L"The pipe could not be opened, so agents cannot connect "
                                    L"(Win32 {}). GTG keeps trying.",
                                    shown_.problem);
    }
    return Text(L"正在開啟。", L"Opening.");
}

void AgentDialog::EnableRange() {
    const BOOL on = IsDlgButtonChecked(IDC_AGENT_TUNE) == BST_CHECKED;
    for (const int id : {IDC_AGENT_MINIMUM, IDC_AGENT_MAXIMUM})
        ::EnableWindow(GetDlgItem(id), on);
}

void AgentDialog::Note(const std::wstring& text) {
    SetDlgItemTextW(IDC_AGENT_NOTE, text.c_str());
}

int AgentDialog::Watts(const int id) const {
    BOOL ok = FALSE;
    const UINT value = ::GetDlgItemInt(m_hWnd, id, &ok, FALSE);
    return ok && value <= static_cast<UINT>(settings::kMaxAgentWatts) ? static_cast<int>(value) : 0;
}

LRESULT AgentDialog::OnTune(WORD, WORD, HWND, BOOL&) {
    EnableRange();
    return 0;
}

LRESULT AgentDialog::OnCopyGuide(WORD, WORD, HWND, BOOL&) {
    bool copied = false;
    if (OpenClipboard()) {
        const HGLOBAL memory = ClipboardText(shown_.guide);
        // Once set, the memory is the clipboard's.
        copied = memory != nullptr && EmptyClipboard() &&
                 SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
        if (memory != nullptr && !copied) GlobalFree(memory);
        CloseClipboard();
    }
    Note(copied ? Text(L"已複製。貼給你的 agent，它會照著設定。能做什麼，仍然由這裡的勾選決定。",
                       L"Copied. Paste it to your agent, which can set itself up from it. What it "
                       L"may do is still decided by the ticks here.")
                : Text(L"剪貼簿正被其他程式使用，請再試一次。",
                       L"Another program is using the clipboard. Try again."));
    return 0;
}

LRESULT AgentDialog::OnSave(WORD, WORD, HWND, BOOL&) {
    settings::AgentPreference wanted;
    wanted.read = IsDlgButtonChecked(IDC_AGENT_READ) == BST_CHECKED;
    wanted.tune = IsDlgButtonChecked(IDC_AGENT_TUNE) == BST_CHECKED;
    wanted.protect = IsDlgButtonChecked(IDC_AGENT_PROTECT) == BST_CHECKED;
    wanted.release = IsDlgButtonChecked(IDC_AGENT_RELEASE) == BST_CHECKED;
    wanted.minimum_w = Watts(IDC_AGENT_MINIMUM);
    wanted.maximum_w = Watts(IDC_AGENT_MAXIMUM);

    const bool ranged = settings::IsValidAgentRange(wanted.minimum_w, wanted.maximum_w);
    if (!ranged && wanted.tune) {
        Note(Text(L"請填入允許的範圍：兩個都是正整數，前面的不大於後面的。",
                  L"Enter the allowed range: two positive numbers, the first no larger than the "
                  L"second."));
        ::SetFocus(GetDlgItem(IDC_AGENT_MINIMUM));
        return 0;
    }
    if (!ranged) wanted.minimum_w = wanted.maximum_w = 0;

    std::wstring error;
    if (!settings::SaveAgentPreference(wanted, error)) {
        // What was taken away is gone now, whatever is stored; what was added
        // is not given until it can be kept.
        current_ = settings::Narrower(current_, wanted);
        allow_(current_);
        logging::Warning(error);
        Note(error + Text(L"\n取消的項目已經立即停用，新增的沒有開放。",
                          L"\nWhat you unticked is off now; what you ticked was not opened."));
        return 0;
    }
    allow_(wanted);
    EndDialog(IDOK);
    return 0;
}

LRESULT AgentDialog::OnCancel(WORD, WORD, HWND, BOOL&) {
    EndDialog(IDCANCEL);
    return 0;
}

}  // namespace gtg::tray
