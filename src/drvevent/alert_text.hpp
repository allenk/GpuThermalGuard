#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "drvevent/episode.hpp"
#include "drvevent/hints.hpp"
#include "localization/localization.hpp"

// The alert's words. The caller formats the times, so these stay pure.
namespace gtg::drvevent {

// Which of its forms the alert takes.
enum class Page : std::uint8_t {
    Error,         // the driver reported an error and carries on
    ResetNow,      // a reset just now: what to do, nothing to read
    Review,        // a reset before the last restart: how to look into it
    NotRestarted,  // a reset Windows has not been restarted since
    Nothing,       // the reader asked, and the log holds no driver event
};

[[nodiscard]] inline Page PageOf(const AlertView& view) noexcept {
    if (view.kind == Kind::None) return Page::Nothing;
    if (view.kind == Kind::Error) return Page::Error;
    if (view.last_session) return Page::Review;
    return view.from_log ? Page::NotRestarted : Page::ResetNow;
}

struct AlertRow {
    std::wstring label;
    std::wstring value;
    std::wstring note;
};

struct AlertText {
    std::wstring title;
    std::wstring when;
    std::vector<std::wstring> orders;  // large and numbered: do these now
    std::wstring order_note;
    std::wstring power;
    std::vector<AlertRow> rows;
    std::wstring advice;
    std::vector<std::wstring> checks;  // small and numbered: look at these in turn
    std::wstring after;
    // Empty where the alert does not offer it.
    std::wstring viewer;
    std::wstring copy;
    std::wstring button;
};

struct AlertTimes {
    std::wstring first;
    std::wstring last;
    std::wstring previous;  // the episode before this one
};

[[nodiscard]] inline std::wstring PowerText(const AlertView& view, const bool english) {
    using supervision::SafePower;
    if (view.kind != Kind::Reset) {
        return english ? L"The power limit is unchanged: only a driver reset lowers it."
                       : L"功率沒有改變：只有驅動重置才會降低功率。";
    }

    switch (view.safe_power) {
        case SafePower::Verified:
            if (view.last_session) {
                return english ? std::format(
                                     L"Safe power ({} W) is in effect. When the GPU has "
                                     L"been stable, restore normal power from the menu of "
                                     L"GTG's tray icon.",
                                     view.safe_power_w)
                               : std::format(
                                     L"目前保持安全功率 {} W。確認穩定後，從 GTG "
                                     L"通知區圖示的選單恢復。",
                                     view.safe_power_w);
            }
            return english
                       ? std::format(
                             L"Safe power ({} W) is in effect until you restore it by hand.",
                             view.safe_power_w)
                       : std::format(L"已降到安全功率 {} W，直到你手動恢復。", view.safe_power_w);
        case SafePower::Unverified:
            return english ? L"Safe power could NOT be confirmed: the driver is not answering. GTG "
                             L"keeps trying, and applies it first after a restart."
                           : L"安全功率「尚未」生效：驅動沒有回應。GTG 會持續重試，"
                             L"重新開機後也會先套用安全功率。";
        case SafePower::NotConfigured:
            return english ? L"No safe power is set, so the power limit is unchanged."
                           : L"沒有設定安全功率，所以功率沒有改變。";
        case SafePower::Service:
            return english ? L"The GTG Service controls the power limit; it was not lowered."
                           : L"功率由 GTG Service 控制，這次沒有降低。";
        case SafePower::Released:
            // Of an old reset nobody knows who released it, or whether it was
            // ever held.
            if (view.from_log) {
                return english ? L"Safe power is not being held now." : L"目前沒有保持安全功率。";
            }
            return english ? L"You restored normal power." : L"你已恢復正常功率。";
        case SafePower::Pending:
            break;
    }
    return english ? L"Applying safe power; not confirmed yet." : L"正在套用安全功率，尚未確認。";
}

[[nodiscard]] inline std::wstring CountText(const AlertView& view, const bool english) {
    const auto times = [&](const unsigned int n, const wchar_t* zh, const wchar_t* one,
                           const wchar_t* many) {
        return english ? std::format(L"{} {}", n, n == 1 ? one : many)
                       : std::format(L"{} {} 次", zh, n);
    };

    std::wstring text;
    if (view.resets > 0) text = times(view.resets, L"重置", L"reset", L"resets");
    if (view.errors > 0) {
        if (!text.empty()) text += english ? L", " : L"、";
        text += times(view.errors, L"錯誤", L"error", L"errors");
    }
    if (view.crashed) {
        if (!text.empty()) text += english ? L", then " : L"，之後";
        text += english ? L"a crash (0x116)" : L"當機（0x116）";
    }
    return text;
}

[[nodiscard]] inline std::wstring HistoryText(const AlertView& view, const Facts& facts,
                                              const std::wstring& previous, const bool english) {
    const bool reset = view.kind == Kind::Reset;
    const unsigned int n = facts.history->nth;
    if (n == 1) {
        if (english) return reset ? L"First reset" : L"First time";
        return reset ? L"第 1 次重置" : L"第 1 次";
    }

    if (!english) return std::format(L"第 {} 次{}，上一次 {}", n, reset ? L"重置" : L"", previous);
    const unsigned int tens = n % 100;
    const wchar_t* ending = tens >= 11 && tens <= 13 ? L"th"
                            : n % 10 == 1            ? L"st"
                            : n % 10 == 2            ? L"nd"
                            : n % 10 == 3            ? L"rd"
                                                     : L"th";
    return std::format(L"{}{} {}; before that {}", n, ending, reset ? L"reset" : L"time", previous);
}

// What is known about the events. A row still being looked up keeps its place;
// one that was not found is left out.
[[nodiscard]] inline std::vector<AlertRow> FactRows(const AlertView& view, const Facts& facts,
                                                    const std::wstring& previous,
                                                    const bool english) {
    const std::wstring looking = english ? L"Looking it up..." : L"查詢中…";
    std::vector<AlertRow> rows;
    if (!facts.records.first.empty()) {
        rows.push_back({english ? L"Event" : L"事件", SourceOf(facts.records.main), L""});
        if (std::wstring words = WordsOf(facts.records.main); !words.empty()) {
            rows.push_back({english ? L"Driver said" : L"驅動原文", std::move(words), L""});
        }
    }
    if (!facts.program.empty()) {
        rows.push_back({english ? L"In front" : L"前景程式", facts.program,
                        english ? L"In front at the time; not necessarily the cause"
                                : L"當時在最前面的程式，不一定是原因"});
    }

    if (view.kind == Kind::Reset && (facts.hardware_errors || !facts.looked)) {
        std::wstring found = looking;
        if (facts.hardware_errors) {
            const unsigned int n = *facts.hardware_errors;
            if (n == 0) {
                found =
                    english ? L"No WHEA record within 10 minutes" : L"前後 10 分鐘沒有 WHEA 紀錄";
            } else {
                found = english ? std::format(L"{} WHEA {} within 10 minutes", n,
                                              n == 1 ? L"record" : L"records")
                                : std::format(L"前後 10 分鐘有 {} 筆 WHEA 紀錄", n);
            }
        }
        rows.push_back({english ? L"Hardware errors" : L"硬體錯誤", std::move(found), L""});
    }
    if (facts.history || !facts.looked) {
        rows.push_back({english ? L"Last 7 days" : L"近 7 天",
                        facts.history ? HistoryText(view, facts, previous, english) : looking,
                        L""});
    }
    return rows;
}

[[nodiscard]] inline std::wstring ErrorAdvice(const AlertView& view, const Facts& facts,
                                              const bool english) {
    // An error read back later is no reason to save anything now.
    const bool now = !view.from_log;
    std::wstring text;
    if (now) {
        text = english ? L"Save your work, and stop GPU jobs if it happens again."
                       : L"請先存檔；再出現就停掉 GPU 工作。";
    }
    if (!facts.history) return text;

    if (facts.history->nth == 1) {
        if (now) {
            return english ? L"Save your work. A single error may mean nothing, or be the first "
                             L"sign of a reset: stop GPU jobs if it happens again."
                           : L"請先存檔。單獨一次不一定有事，但也可能是重置的前兆："
                             L"再出現就停掉 GPU 工作。";
        }
        return english ? L"A single error may mean nothing, or be the first sign of a reset: if it "
                         L"happens again, save your work and stop GPU jobs."
                       : L"單獨一次不一定有事，但也可能是重置的前兆：再出現就先存檔，"
                         L"並停掉 GPU 工作。";
    }
    if (english && now) text += L' ';
    text += english ? L"It has happened before in the last 7 days: if it is always the same "
                      L"program, look at that program first; if not, at the driver or the hardware."
                    : L"近 7 天不只一次：如果都是同一個程式，先查那個程式；"
                      L"不同程式也會發生，再查驅動或硬體。";
    return text;
}

[[nodiscard]] inline std::vector<std::wstring> ResetChecks(const Facts& facts, const bool english) {
    std::vector<std::wstring> checks;
    if (facts.hardware_errors.value_or(0) > 0) {
        checks.push_back(english ? L"Windows logged hardware errors: check the slot and the power "
                                   L"cables first"
                                 : L"Windows 記錄到硬體錯誤：先檢查插槽和供電線");
    }
    checks.push_back(english ? L"Driver updated recently: reinstall it clean, or go back one "
                               L"version"
                             : L"剛更新過驅動：乾淨重裝，或退回前一版");
    checks.push_back(english ? L"Always the same program: update it or stop using it"
                             : L"每次都是同一個程式：先更新或停用它");
    checks.push_back(english ? L"Neither: check temperature, power cables and the slot, then "
                               L"consider repair"
                             : L"都不是：檢查溫度、供電線和插槽，再考慮送修");
    return checks;
}

[[nodiscard]] inline AlertText Describe(const AlertView& view, const Facts& facts,
                                        const localization::UiLanguage language,
                                        const AlertTimes& times) {
    const bool english = language == localization::UiLanguage::English;
    AlertText text;
    text.copy = english ? L"Copy details" : L"複製資訊";
    text.button = english ? L"Got it" : L"知道了";

    const Page page = PageOf(view);
    if (page == Page::Nothing) {
        text.copy.clear();
        text.button = english ? L"Close" : L"關閉";
        if (facts.unreadable) {
            text.title = english ? L"The System log could not be read" : L"無法讀取 System 記錄";
            text.when = english ? L"The Windows Event Log service did not answer. Try again later."
                                : L"Windows 的事件記錄服務沒有回應，請稍後再試。";
        } else {
            text.title = english ? L"No GPU driver events" : L"沒有 GPU 驅動事件";
            text.when = english ? L"The System log, as it is now, holds no driver error or reset."
                                : L"System 記錄目前的內容裡，沒有驅動錯誤或重置。";
        }
        return text;
    }

    const std::wstring count = CountText(view, english);
    if (view.first_ms == view.last_ms) {
        text.when = std::format(L"{} · {}", times.first, count);
    } else {
        text.when = english
                        ? std::format(L"Since {} · {} · last {}", times.first, count, times.last)
                        : std::format(L"{} 開始 · {} · 最後 {}", times.first, count, times.last);
    }
    text.power = PowerText(view, english);

    if (page == Page::ResetNow) {
        text.title = english ? L"The GPU driver was reset (TDR)" : L"GPU 驅動程式已重置（TDR）";
        if (english) {
            text.orders = {L"Save and back up your work now", L"Stop GPU jobs",
                           L"Restart Windows soon"};
        } else {
            text.orders = {L"立刻存檔、備份重要工作", L"停掉 GPU 工作", L"盡快重新啟動 Windows"};
        }
        text.order_note = english ? L"Choose Restart, not Shut down. Hold the power button only if "
                                    L"the screen is frozen."
                                  : L"請選「重新啟動」，不要關機再開。畫面卡死時才長按電源鍵。";
        text.after = english ? L"After the restart GTG shows this record again, with how to "
                               L"investigate it."
                             : L"重新啟動後，GTG 會再顯示這次的紀錄和調查方法。";
        return text;
    }

    text.viewer = english ? L"Open Event Viewer" : L"開啟事件檢視器";
    text.rows = FactRows(view, facts, times.previous, english);
    if (page == Page::Error) {
        text.title = english ? L"The driver reported a GPU error" : L"驅動程式回報 GPU 錯誤";
        text.advice = ErrorAdvice(view, facts, english);
    } else if (page == Page::Review) {
        text.title = english ? L"The last GPU driver reset: now is the time to look into it"
                             : L"上次的 GPU 驅動重置：現在可以查原因";
        text.advice = english ? L"Check in this order:" : L"依序檢查：";
        text.checks = ResetChecks(facts, english);
    } else {
        text.title = english ? L"The GPU driver was reset, and Windows has not restarted since"
                             : L"GPU 驅動曾經重置，Windows 還沒有重新啟動";
        text.advice = english
                          ? L"Save your work and restart Windows: choose Restart, not Shut down. "
                            L"Look for the cause after that."
                          : L"請先存檔，再重新啟動 Windows：選「重新啟動」，不要關機再開。"
                            L"之後再查原因。";
    }
    return text;
}

// The ways a look-up still running can end, so the window can have room for the
// longest of them before it knows.
[[nodiscard]] inline std::array<Facts, 2> Outcomes(const Facts& facts) {
    std::array<Facts, 2> outcomes{facts, facts};
    for (Facts& one : outcomes)
        one.looked = true;
    outcomes[0].history = History{1, 0};
    outcomes[0].hardware_errors = 0;
    outcomes[1].history = History{88, 1};
    outcomes[1].hardware_errors = 88;
    return outcomes;
}

// What is put on the clipboard, for a bug report or a search. Nothing in it
// names the machine, its user or a folder.
[[nodiscard]] inline std::wstring DetailsText(const AlertView& view, const Facts& facts,
                                              const localization::UiLanguage language,
                                              const AlertTimes& times, const std::wstring& product,
                                              const std::vector<std::wstring>& event_times) {
    const bool english = language == localization::UiLanguage::English;
    const AlertText shown = Describe(view, facts, language, times);
    std::wstring text = std::format(L"{}\r\n{}\r\n{}\r\n", shown.title, shown.when, shown.power);
    for (const AlertRow& row : FactRows(view, facts, times.previous, english)) {
        text += std::format(L"{}{}{}\r\n", row.label, english ? L": " : L"：", row.value);
    }

    text += product;
    if (!facts.windows.empty()) text += L" · Windows " + facts.windows;
    if (!facts.driver.empty()) text += L" · NVIDIA " + facts.driver;
    text += L"\r\n\r\n";
    for (std::size_t i = 0; i < facts.records.first.size() && i < event_times.size(); ++i) {
        const Event& event = facts.records.first[i];
        text += std::format(L"{}  {}  {}\r\n", event_times[i], SourceOf(event), WordsOf(event));
    }
    return text;
}

}  // namespace gtg::drvevent
