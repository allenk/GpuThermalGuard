// Plays recorded driver events through GTG's own listener and alert, so a
// reader can judge how it looks and sounds. The log is a stand-in inside this
// program: no driver reset, no System log, no registry, no power limit. Only
// "Open Event Viewer" is real, and its times are this program's own, so it
// comes up empty.
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "drvevent/monitor.hpp"
#include "fake_event_log.hpp"

namespace {

using gtg::drvevent::Monitor;
using gtg::drvevent::MonitorOptions;
using gtg::localization::UiLanguage;
using gtg::supervision::SafePower;

constexpr UINT_PTR kNextEvent = 1;
constexpr UINT_PTR kSafePower = 2;
constexpr UINT_PTR kShowLast = 3;
constexpr UINT kAskSafePower = WM_APP + 1;
constexpr std::int64_t kDayMs = 86'400'000;
// Quiet stretches are cut to this; the times shown keep the recorded gaps.
constexpr std::int64_t kLongestWaitMs = 3'000;

enum Command : int {
    kFirstDay = 100,
    kSecondDay,
    kOneError,
    kThirdError,
    kOneReset,
    kNotVerified,
    kReview,
    kHardware,
    kCrash,
    kNothing,
    kEnglish,
};

struct Scheduled {
    fake_log::Record record;
    std::int64_t offset_ms{};
};

// When each of fake_log::kSamples was written, from the first of its day.
constexpr std::int64_t kOffsets[]{
    0, 3'211'672, 5'422'100, 5'422'219, 5'469'279, 7'620'768, 11'612'280, 0,
    4, 4,         11'541,    43'442,    1'521'664, 1'578'916, 1'607'401,
};
constexpr std::size_t kFirstDayCount = 7;

struct Demo {
    HWND window{};
    HWND status{};
    HWND english{};
    std::unique_ptr<Monitor> monitor;
    std::vector<Scheduled> events;
    std::size_t next{};
    std::int64_t start_ms{};
    bool verifies{true};
};

Demo demo;

void ScheduleNext() {
    if (demo.next >= demo.events.size()) {
        SetWindowTextW(demo.status, L"播放完畢。警示會留著，直到按下「知道了」。");
        return;
    }
    const std::int64_t before = demo.next == 0 ? 0 : demo.events[demo.next - 1].offset_ms;
    const std::int64_t wait =
        std::clamp<std::int64_t>(demo.events[demo.next].offset_ms - before, 10, kLongestWaitMs);
    SetWindowTextW(demo.status, (L"播放中：第 " + std::to_wstring(demo.next + 1) + L" / " +
                                 std::to_wstring(demo.events.size()) + L" 筆")
                                    .c_str());
    SetTimer(demo.window, kNextEvent, static_cast<UINT>(wait), nullptr);
}

// `past` is in the log before GTG starts: an earlier run has heard of it, and
// nobody has looked into it.
void Play(const std::vector<fake_log::Record>& past, std::vector<Scheduled> events,
          const std::int64_t start_ms, const bool verifies) {
    KillTimer(demo.window, kNextEvent);
    KillTimer(demo.window, kSafePower);
    KillTimer(demo.window, kShowLast);
    demo.monitor.reset();
    fake_log::Reset();
    std::uint64_t mark = 0;
    for (const auto& record : past)
        mark = fake_log::Write(record);

    const bool english = SendMessageW(demo.english, BM_GETCHECK, 0, 0) == BST_CHECKED;
    MonitorOptions options;
    options.api = fake_log::Api();
    options.load_mark = [mark]() -> std::optional<std::uint64_t> {
        return mark;
    };
    options.load_reviewed = []() -> std::optional<std::uint64_t> {
        return 0;
    };
    options.save_reviewed = [](std::uint64_t) {
    };
    options.load_program = [] {
        return gtg::drvevent::EventProgram{1, L"example.exe"};
    };
    options.load_reset = [held = !past.empty()] {
        return held;
    };
    options.alert.program_in_front = &gtg::drvevent::ProgramInFront;
    options.alert.language = [english] {
        return english ? UiLanguage::English : UiLanguage::TraditionalChinese;
    };
    demo.monitor = std::make_unique<Monitor>(std::move(options));
    demo.monitor->Start([window = demo.window] { PostMessageW(window, kAskSafePower, 0, 0); });

    demo.events = std::move(events);
    demo.next = 0;
    demo.start_ms = start_ms;
    demo.verifies = verifies;
    if (!past.empty()) SetTimer(demo.window, kSafePower, 1'500, nullptr);
    ScheduleNext();
}

std::vector<Scheduled> Recorded(const std::size_t first, const std::size_t count) {
    std::vector<Scheduled> events;
    for (std::size_t i = first; i < first + count; ++i) {
        const auto& sample = fake_log::kSamples[i];
        events.push_back({fake_log::Driver(sample.id, sample.text, 0), kOffsets[i]});
    }
    return events;
}

void OnCommand(const int command) {
    const std::int64_t now = gtg::drvevent::UnixNowMs();
    const std::int64_t boot = now - static_cast<std::int64_t>(GetTickCount64());
    const auto old = [](const wchar_t* text, const std::int64_t at) {
        return fake_log::Driver(153, text, at);
    };
    const std::vector<Scheduled> reset{{old(L"UCodeReset TDR occurred on GPUID:100", 0), 0}};
    const std::vector<fake_log::Record> before{
        old(L"GpuRcReset TDR occurred on GPUID:100", boot - 90'000)};
    switch (command) {
        case kFirstDay:
            Play({}, Recorded(0, kFirstDayCount), now, true);
            break;
        case kSecondDay:
            Play({}, Recorded(kFirstDayCount, std::size(fake_log::kSamples) - kFirstDayCount), now,
                 true);
            break;
        case kOneError:
            Play({}, Recorded(kFirstDayCount, 1), now, true);
            break;
        case kThirdError:
            Play({old(L"Error occurred on GPUID: 100", now - 2 * kDayMs),
                  old(L"Error occurred on GPUID: 100", now - kDayMs)},
                 Recorded(kFirstDayCount, 1), now, true);
            break;
        case kOneReset:
            Play({}, reset, now, true);
            break;
        case kNotVerified:
            Play({}, reset, now, false);
            break;
        case kReview:
            Play(before, {}, now, true);
            break;
        case kHardware:
            Play({before[0], fake_log::Hardware(boot - 95'000), fake_log::Hardware(boot - 80'000)},
                 {}, now, true);
            break;
        case kCrash:
            Play(before, {{fake_log::Crash(0), 0}}, boot + 15'000, true);
            break;
        case kNothing:
            Play({}, {}, now, true);
            // As from the menu, once the start is over.
            SetTimer(demo.window, kShowLast, 300, nullptr);
            break;
        default:
            break;
    }
}

LRESULT CALLBACK Procedure(const HWND window, const UINT message, const WPARAM wparam,
                           const LPARAM lparam) {
    switch (message) {
        case WM_COMMAND:
            if (HIWORD(wparam) == BN_CLICKED) OnCommand(LOWORD(wparam));
            return 0;
        case WM_TIMER:
            KillTimer(window, wparam);
            if (wparam == kNextEvent && demo.next < demo.events.size()) {
                auto& event = demo.events[demo.next++];
                event.record.unix_ms = demo.start_ms + event.offset_ms;
                (void)fake_log::Write(event.record);
                ScheduleNext();
            } else if (wparam == kSafePower && demo.monitor) {
                demo.monitor->SafePowerChanged(
                    demo.verifies ? SafePower::Verified : SafePower::Unverified, 250);
            } else if (wparam == kShowLast && demo.monitor) {
                demo.monitor->ShowLast();
            }
            return 0;
        case kAskSafePower:
            // About what the supervisor's own look takes to come round.
            SetTimer(window, kSafePower, 500, nullptr);
            return 0;
        case WM_DESTROY:
            demo.monitor.reset();
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(window, message, wparam, lparam);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // GTG runs elevated and this does not have to: Event Viewer then opens with
    // the rights of whoever started it.
    SetEnvironmentVariableW(L"__COMPAT_LAYER", L"RunAsInvoker");

    WNDCLASSEXW type{sizeof(type)};
    type.lpfnWndProc = &Procedure;
    type.hInstance = instance;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    type.lpszClassName = L"GtgDriverAlertDemo";
    RegisterClassExW(&type);

    const int dpi = static_cast<int>(GetDpiForSystem());
    const auto px = [dpi](const int dip) {
        return MulDiv(dip, dpi, 96);
    };
    RECT frame{0, 0, px(420), px(524)};
    constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectExForDpi(&frame, kStyle, FALSE, 0, static_cast<UINT>(dpi));
    demo.window = CreateWindowExW(0, type.lpszClassName, L"GTG 驅動警示試播", kStyle, CW_USEDEFAULT,
                                  CW_USEDEFAULT, frame.right - frame.left, frame.bottom - frame.top,
                                  nullptr, nullptr, instance, nullptr);
    if (!demo.window) return 1;

    const HFONT font =
        CreateFontW(-px(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0,
                    CLEARTYPE_QUALITY, 0, L"Microsoft JhengHei UI");
    int y = 14;
    const auto add = [&](const wchar_t* type_name, const wchar_t* text, const DWORD style,
                         const int id, const int height) {
        const HWND child = CreateWindowExW(
            0, type_name, text, WS_CHILD | WS_VISIBLE | style, px(16), px(y), px(388), px(height),
            demo.window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
        SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        y += height + 6;
        return child;
    };
    add(L"STATIC",
        L"只在這個程式裡重播，不會碰驅動、系統記錄或功率。\n"
        L"間隔最多等 3 秒；警示上的時間保留原本的間隔。",
        0, 0, 42);

    const struct {
        const wchar_t* label;
        int command;
    } plays[]{
        {L"12-10 的 7 筆（6 次重置、1 次錯誤）", kFirstDay},
        {L"12-24 的 8 筆（只有錯誤）", kSecondDay},
        {L"A　一次錯誤，近 7 天第一次", kOneError},
        {L"A　一次錯誤，近 7 天第三次", kThirdError},
        {L"B　一次重置，安全功率已驗證", kOneReset},
        {L"B　一次重置，安全功率無法驗證", kNotVerified},
        {L"C　重新啟動之後", kReview},
        {L"C　重新啟動之後，有硬體錯誤紀錄", kHardware},
        {L"C　重新啟動之後，上次當機", kCrash},
        {L"D　選單「上次驅動事件」，沒有事件", kNothing},
    };

    for (const auto& play : plays)
        add(L"BUTTON", play.label, BS_PUSHBUTTON | WS_TABSTOP, play.command, 32);
    demo.english = add(L"BUTTON", L"警示用英文顯示", BS_AUTOCHECKBOX | WS_TABSTOP, kEnglish, 24);
    demo.status = add(L"STATIC", L"按一個按鈕開始。", 0, 0, 24);

    ShowWindow(demo.window, show_command);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(demo.window, &message)) continue;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    DeleteObject(font);
    return 0;
}
