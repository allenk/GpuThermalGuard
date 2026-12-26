#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <utility>

#include <atlbase.h>
#include <atlapp.h>
#include <atlwin.h>

#include "settings/settings.hpp"
#include "tray/agent_resource.h"

// What agents may do: the only place it is set. GTG runs elevated, which is
// what writing it to HKLM needs; no program without those rights can.
namespace gtg::tray {

class AgentDialog final : public ATL::CDialogImpl<AgentDialog> {
public:
    enum { IDD = IDD_AGENT };

    // What the page says besides the choices.
    struct Shown {
        // The card's own range, or zero while it is unknown.
        int minimum_w{};
        int maximum_w{};
        // The pipe is up, or the Win32 error that keeps it from being.
        bool listening{};
        unsigned long problem{};
        // How to set gtg-mcp.exe up, for the button that copies it.
        std::string guide;
    };

    // `allow` is called with what is allowed from that moment on, also when
    // saving it failed: a permission taken away is gone at once.
    AgentDialog(settings::AgentPreference current, Shown shown,
                std::function<void(const settings::AgentPreference&)> allow)
        : current_(std::move(current)), shown_(std::move(shown)), allow_(std::move(allow)) {}

    BEGIN_MSG_MAP(AgentDialog)
    MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
    COMMAND_ID_HANDLER(IDC_AGENT_TUNE, OnTune)
    COMMAND_ID_HANDLER(IDC_AGENT_COPY_GUIDE, OnCopyGuide)
    COMMAND_ID_HANDLER(IDOK, OnSave)
    COMMAND_ID_HANDLER(IDCANCEL, OnCancel)
    END_MSG_MAP()

private:
    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnTune(WORD, WORD, HWND, BOOL&);
    LRESULT OnCopyGuide(WORD, WORD, HWND, BOOL&);
    LRESULT OnSave(WORD, WORD, HWND, BOOL&);
    LRESULT OnCancel(WORD, WORD, HWND, BOOL&);

    void Localize();
    void EnableRange();
    void Note(const std::wstring& text);
    [[nodiscard]] std::wstring StateNote() const;
    [[nodiscard]] int Watts(int id) const;

    settings::AgentPreference current_;
    Shown shown_;
    std::function<void(const settings::AgentPreference&)> allow_;
};

}  // namespace gtg::tray
