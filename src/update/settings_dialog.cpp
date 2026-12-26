#include "update/settings_dialog.hpp"

#include <cwctype>

#include "localization/localization.hpp"
#include "update/source.hpp"

namespace gtg::update {
namespace {

std::wstring Trim(std::wstring text) {
    while (!text.empty() && std::iswspace(text.back()))
        text.pop_back();
    std::size_t begin = 0;
    while (begin < text.size() && std::iswspace(text[begin]))
        ++begin;
    return text.substr(begin);
}

std::wstring PinText(const UpdatePreference& preference) {
    if (!preference.pin) return {};
    const std::string hex = ToHex(*preference.pin);
    return std::wstring(hex.begin(), hex.end());
}

}  // namespace

LRESULT UpdateSettingsDialog::OnInitDialog(UINT, WPARAM, LPARAM, BOOL&) {
    SetWindowTextW(localization::Select(L"更新設定", L"Update Settings").data());
    SetDlgItemTextW(
        IDC_UPDATE_SOURCE_LABEL,
        localization::Select(
            L"更新來源：留空是 GitHub 上的公開版本；或填 UNC 路徑（\\\\server\\share\\GTG），"
            L"或另一台 GTG 的位址（http://192.168.0.x）",
            L"Update source: empty for the public releases on GitHub, a UNC path "
            L"(\\\\server\\share\\GTG), or another GTG (http://192.168.0.x)")
            .data());
    SetDlgItemTextW(
        IDC_UPDATE_AUTO_CHECK,
        localization::Select(L"自動檢查更新（只提示，不會自動安裝）",
                             L"Check automatically (it only tells you; nothing installs "
                             L"on its own)")
            .data());
    SetDlgItemTextW(
        IDC_UPDATE_PIN_LABEL,
        localization::Select(L"簽章釘選：簽署憑證的 SHA-256（選填）",
                             L"Signer pin: the signing certificate's SHA-256 (optional)")
            .data());
    SetDlgItemTextW(IDC_UPDATE_SERVE,
                    localization::Format(L"提供這台的版本給下列位址的 GTG（TCP {}）：",
                                         L"Offer this build to GTGs at these addresses (TCP {}):",
                                         current_.serve_port)
                        .c_str());
    SetDlgItemTextW(IDOK, localization::Select(L"儲存", L"Save").data());
    SetDlgItemTextW(IDCANCEL, localization::Select(L"取消", L"Cancel").data());
    shown_source_ = current_.source_invalid ? current_.source_text : current_.source;
    SetDlgItemTextW(IDC_UPDATE_SOURCE, shown_source_.c_str());
    SetDlgItemTextW(IDC_UPDATE_PIN, PinText(current_).c_str());
    CheckDlgButton(IDC_UPDATE_AUTO_CHECK, current_.auto_check ? BST_CHECKED : BST_UNCHECKED);
    SetDlgItemTextW(IDC_UPDATE_THIS_BUILD, this_build_.c_str());
    SetDlgItemTextW(IDC_UPDATE_SOURCE_RELEASE, source_release_.c_str());
    CheckDlgButton(IDC_UPDATE_SERVE, current_.serve ? BST_CHECKED : BST_UNCHECKED);
    shown_allow_ = current_.serve_allow_text;
    SetDlgItemTextW(IDC_UPDATE_SERVE_ALLOW, shown_allow_.c_str());
    SetDlgItemTextW(IDC_UPDATE_SERVE_STATUS, serve_status_.c_str());
    std::wstring note;
    if (unsigned_build_) {
        note = localization::Select(
            L"這台的 GTG 沒有簽章：以它為來源的 GTG 都會拒絕它提供的檔案。請從簽過的安裝提供。",
            L"This GTG is not signed: every GTG that uses it as its source refuses what it serves. "
            L"Serve from a signed install.");
        note += L"\n";
    }
    if (current_.source_invalid) {
        note += localization::Select(
            L"儲存的更新來源無法使用，這台不會更新。請改正，或清空改用 GitHub。",
            L"The stored source cannot be used, so nothing is updated. "
            L"Correct it, or clear it for GitHub.");
        note += L"\n";
    }
    note += localization::Select(
        L"設定釘選後，只安裝由那張憑證簽署的檔案，不論來源。沒有釘選時，GitHub 來源只安裝這個專案"
        L"自己的憑證簽署的檔案；UNC 來源則是任何能寫入它的人，都能發佈這台會安裝的版本。",
        L"With a pin, only files signed with that certificate are installed, from any source. "
        L"Without one, GitHub installs only files signed with the project's own certificate, "
        L"and a UNC source means trusting anyone who can write to it.");
    note += localization::Select(
        L"\n另一台 GTG 當來源時一定有釘選（沒設就用公開版的憑證），而且不會降版。提供版本只限私有網段的"
        L"位址或範圍，例如 192.168.0.23 或 192.168.0.0/24；GTG 不會改防火牆。",
        L"\nAnother GTG as the source always has a pin (the public one when none is set) and "
        L"never downgrades. Serving is limited to private addresses or ranges, such as "
        L"192.168.0.23 or 192.168.0.0/24; GTG does not change the firewall.");
    Note(note);
    return TRUE;
}

std::wstring UpdateSettingsDialog::Text(const int id) const {
    wchar_t buffer[1024]{};
    ::GetDlgItemTextW(m_hWnd, id, buffer, 1024);
    return Trim(buffer);
}

void UpdateSettingsDialog::Note(const std::wstring& text) {
    SetDlgItemTextW(IDC_UPDATE_NOTE, text.c_str());
}

LRESULT UpdateSettingsDialog::OnSave(WORD, WORD, HWND, BOOL&) {
    const std::wstring source = Text(IDC_UPDATE_SOURCE);
    std::wstring pin = Text(IDC_UPDATE_PIN);
    // Saving the other settings never turns an unusable source into GitHub.
    const bool keep_source = current_.source_invalid && source == shown_source_;
    if (!keep_source && !source.empty() && !IsConfigurableSource(source)) {
        Note(std::wstring(localization::Select(
            L"來源請留空（GitHub）、填 UNC 路徑，例如 \\\\server\\share\\GTG（提權的 GTG 看不到磁碟機代號），"
            L"或填私有網段的 GTG 位址，例如 http://192.168.0.23（不能用名稱）。",
            L"Leave the source empty for GitHub, enter a UNC path such as \\\\server\\share\\GTG "
            L"(an elevated GTG does not see mapped drive letters), or a GTG at a private "
            L"address such as http://192.168.0.23 (no names).")));
        ::SetFocus(GetDlgItem(IDC_UPDATE_SOURCE));
        return 0;
    }
    const std::wstring allow_text = Text(IDC_UPDATE_SERVE_ALLOW);
    const bool keep_allow = !current_.serve_problem.empty() && allow_text == shown_allow_;
    const AllowList allow = ParseAllowList(allow_text);
    if (!keep_allow && !allow.refused.empty()) {
        Note(localization::Format(
            L"{} 不能用：允許清單只收私有網段的位址或範圍，例如 192.168.0.23 或 192.168.0.0/24。",
            L"{} cannot be used: the allow list takes private addresses or ranges only, such as "
            L"192.168.0.23 or 192.168.0.0/24.",
            allow.refused));
        ::SetFocus(GetDlgItem(IDC_UPDATE_SERVE_ALLOW));
        return 0;
    }
    for (wchar_t& c : pin)
        c = static_cast<wchar_t>(std::towupper(c));
    if (!pin.empty() && !ParseDigest(std::wstring_view(pin))) {
        Note(std::wstring(localization::Select(L"簽章釘選必須是 64 個十六進位數字。",
                                               L"The signer pin must be 64 hex digits.")));
        ::SetFocus(GetDlgItem(IDC_UPDATE_PIN));
        return 0;
    }
    std::wstring error;
    if ((!keep_source && !SaveUpdateSource(source, error)) || !SaveUpdatePin(pin, error) ||
        !SaveUpdateAutoCheck(IsDlgButtonChecked(IDC_UPDATE_AUTO_CHECK) == BST_CHECKED, error) ||
        (!keep_allow && !SaveServeAllow(allow.ranges, error)) ||
        !SaveServe(IsDlgButtonChecked(IDC_UPDATE_SERVE) == BST_CHECKED, error)) {
        Note(error);
        return 0;
    }
    EndDialog(IDOK);
    return 0;
}

LRESULT UpdateSettingsDialog::OnCancel(WORD, WORD, HWND, BOOL&) {
    EndDialog(IDCANCEL);
    return 0;
}

}  // namespace gtg::update
