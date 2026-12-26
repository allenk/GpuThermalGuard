#include "drvevent/alert_window.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <mutex>
#include <utility>
#include <vector>

#include "drvevent/viewer_command.hpp"
#include "logging/logger.hpp"

namespace gtg::drvevent {
namespace {

constexpr wchar_t kClassName[] = L"GpuThermalGuard.DriverAlert.v1";
constexpr UINT kRaise = WM_APP + 1;
constexpr UINT kChanged = WM_APP + 2;
constexpr UINT kClose = WM_APP + 3;
constexpr UINT_PTR kTopmostTimer = 1;
constexpr UINT_PTR kNoteTimer = 2;
constexpr UINT kNoteMs = 2'000;
// A program that puts itself on top later covers the alert at most this long.
constexpr UINT kTopmostMs = 2'000;
constexpr DWORD kCloseWaitMs = 2'000;

constexpr COLORREF kBackground = RGB(28, 30, 34);
constexpr COLORREF kBorder = RGB(72, 76, 84);
constexpr COLORREF kText = RGB(240, 241, 243);
constexpr COLORREF kDim = RGB(172, 177, 186);
constexpr COLORREF kRed = RGB(232, 72, 72);
constexpr COLORREF kAmber = RGB(240, 173, 40);
constexpr COLORREF kGreen = RGB(110, 196, 116);
constexpr COLORREF kButton = RGB(60, 64, 73);
constexpr COLORREF kButtonHot = RGB(82, 88, 100);
constexpr COLORREF kRule = RGB(52, 55, 62);

int Scale(const int dip, const UINT dpi) noexcept {
    return MulDiv(dip, static_cast<int>(dpi), 96);
}

struct Font {
    HFONT value{};

    Font(const int dip, const int weight, const UINT dpi) noexcept
        : value(CreateFontW(-Scale(dip, dpi), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH | FF_DONTCARE, L"Microsoft JhengHei UI")) {}

    ~Font() {
        if (value) DeleteObject(value);
    }

    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;
};

void Fill(HDC dc, const RECT& rect, const COLORREF color) noexcept {
    SetDCBrushColor(dc, color);
    FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

void Frame(HDC dc, const RECT& rect, const COLORREF color) noexcept {
    SetDCBrushColor(dc, color);
    FrameRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

COLORREF PowerColor(const AlertView& view) noexcept {
    using supervision::SafePower;
    if (view.kind != Kind::Reset || view.safe_power == SafePower::Released) return kDim;
    return view.safe_power == SafePower::Verified ? kGreen : kAmber;
}

COLORREF StripeColor(const AlertView& view) noexcept {
    const Page page = PageOf(view);
    if (page == Page::Nothing) return kBorder;
    return page == Page::ResetNow || page == Page::NotRestarted ? kRed : kAmber;
}

// Event Viewer runs beside GTG, not under it: no inherited handle, and the
// supervisor that starts it is in no job, so it outlives both.
bool StartViewer(const std::wstring& command) {
    std::wstring line = command;
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr,
                        nullptr, &startup, &process)) {
        return false;
    }

    // The click made this process the one that may choose what comes to the
    // front.
    (void)AllowSetForegroundWindow(process.dwProcessId);
    (void)ResumeThread(process.hThread);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

bool CopyToClipboard(const HWND window, const std::wstring& text) {
    // Another program may be holding it for a moment.
    bool open = false;
    for (int i = 0; i < 10 && !open; ++i) {
        open = OpenClipboard(window) != FALSE;
        if (!open) Sleep(10);
    }
    if (!open) return false;

    const std::size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    void* to = memory ? GlobalLock(memory) : nullptr;
    bool copied = false;
    if (to) {
        std::memcpy(to, text.c_str(), bytes);
        GlobalUnlock(memory);
        copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory);
    }
    // Set, it belongs to the clipboard.
    if (memory && !copied) GlobalFree(memory);
    CloseClipboard();
    return copied;
}

SYSTEMTIME LocalClock(const std::int64_t unix_ms) noexcept {
    const std::int64_t ticks = unix_ms * 10'000 + 116'444'736'000'000'000;
    const FILETIME file{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
    SYSTEMTIME utc{};
    SYSTEMTIME local{};
    if (!FileTimeToSystemTime(&file, &utc) ||
        !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        return utc;
    }
    return local;
}

}  // namespace

Press AlertButtons::At(const POINT point) const noexcept {
    if (PtInRect(&dismiss, point)) return Press::Dismiss;
    if (PtInRect(&viewer, point)) return Press::Viewer;
    return PtInRect(&copy, point) ? Press::Copy : Press::None;
}

std::int64_t UnixNowMs() noexcept {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const auto ticks = (static_cast<std::int64_t>(now.dwHighDateTime) << 32) |
                       static_cast<std::int64_t>(now.dwLowDateTime);
    return (ticks - 116'444'736'000'000'000) / 10'000;
}

std::wstring LocalTime(const std::int64_t unix_ms, const std::int64_t now_ms, const bool seconds) {
    const SYSTEMTIME at = LocalClock(unix_ms);
    const SYSTEMTIME today = LocalClock(now_ms);
    std::wstring clock = std::format(L"{:02}:{:02}", at.wHour, at.wMinute);
    if (seconds) clock += std::format(L":{:02}", at.wSecond);
    if (at.wYear == today.wYear && at.wMonth == today.wMonth && at.wDay == today.wDay) return clock;
    return std::format(L"{:02}-{:02} {}", at.wMonth, at.wDay, clock);
}

SIZE PaintAlert(HDC dc, const AlertText& text, const AlertView& view, const UINT dpi,
                const PaintState& state, const bool draw, AlertButtons* buttons) {
    const int width = Scale(440, dpi);
    const int left = Scale(22, dpi);
    const int right = width - Scale(18, dpi);
    const int indented = left + Scale(20, dpi);
    const int thin = std::max(1, Scale(1, dpi));
    const Font title(17, FW_SEMIBOLD, dpi);
    const Font order(15, FW_SEMIBOLD, dpi);
    const Font body(13, FW_NORMAL, dpi);
    const Font small_font(12, FW_NORMAL, dpi);
    const HGDIOBJ previous = SelectObject(dc, body.value);
    SetBkMode(dc, TRANSPARENT);

    // Measured with the same flags it is drawn with, so nothing is cut off in
    // either language.
    const auto words = [&](const std::wstring& what, const Font& font, const COLORREF color,
                           const int x, const int y, const bool paint) {
        constexpr UINT kFlags = DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX;
        SelectObject(dc, font.value);
        RECT box{x, y, right, y};
        const auto length = static_cast<int>(what.size());
        const int height = DrawTextW(dc, what.c_str(), length, &box, kFlags | DT_CALCRECT);
        if (paint) {
            box = {x, y, right, y + height};
            SetTextColor(dc, color);
            DrawTextW(dc, what.c_str(), length, &box, kFlags);
        }
        return height;
    };
    const auto wide = [&](const std::wstring& what) {
        SelectObject(dc, body.value);
        SIZE size{};
        GetTextExtentPoint32W(dc, what.c_str(), static_cast<int>(what.size()), &size);
        return static_cast<int>(size.cx);
    };

    const auto rows = [&](int y, const bool paint) {
        int labels = 0;
        for (const AlertRow& row : text.rows)
            labels = std::max(labels, wide(row.label));
        const int column = left + labels + Scale(14, dpi);

        if (paint) Fill(dc, {left, y, right, y + thin}, kRule);
        y += Scale(9, dpi);
        for (const AlertRow& row : text.rows) {
            words(row.label, body, kDim, left, y, paint);
            y += words(row.value, body, kText, column, y, paint);
            if (!row.note.empty()) y += words(row.note, small_font, kDim, column, y, paint);
            y += Scale(5, dpi);
        }
        y += Scale(4, dpi);
        if (paint) Fill(dc, {left, y, right, y + thin}, kRule);
        return y + Scale(10, dpi);
    };
    const auto lines = [&](const bool paint) {
        int y = Scale(16, dpi);
        y += words(text.title, title, kText, left, y, paint) + Scale(4, dpi);
        y += words(text.when, body, kDim, left, y, paint) + Scale(12, dpi);

        int number = 0;
        for (const std::wstring& what : text.orders) {
            words(std::to_wstring(++number), order, kRed, left, y, paint);
            y += words(what, order, kText, indented, y, paint) + Scale(5, dpi);
        }
        if (!text.order_note.empty()) {
            y += words(text.order_note, body, kDim, indented, y, paint) + Scale(12, dpi);
        }
        if (!text.power.empty()) {
            y += words(text.power, body, PowerColor(view), left, y, paint) + Scale(10, dpi);
        }
        if (!text.rows.empty()) y = rows(y, paint);

        if (!text.advice.empty()) {
            y += words(text.advice, body, kText, left, y, paint) + Scale(6, dpi);
        }
        number = 0;
        for (const std::wstring& what : text.checks) {
            words(std::to_wstring(++number) + L".", body, kDim, left, y, paint);
            y += words(what, body, kText, indented, y, paint) + Scale(4, dpi);
        }
        if (!text.after.empty()) {
            y += words(text.after, body, kDim, left, y, paint) + Scale(4, dpi);
        }
        return y + Scale(10, dpi);
    };

    const int tall = Scale(30, dpi);
    const int below = Scale(16, dpi);
    const SIZE size{width, std::max(lines(false) + tall + below, state.least_height)};
    const int bottom = size.cy - below;
    const int top = bottom - tall;
    AlertButtons at;
    at.dismiss = {right - Scale(92, dpi), top, right, bottom};
    int x = left;
    const auto place = [&](const std::wstring& label, RECT& button) {
        if (label.empty()) return;
        button = {x, top, x + wide(label) + Scale(24, dpi), bottom};
        x = button.right + Scale(8, dpi);
    };
    place(text.viewer, at.viewer);
    place(text.copy, at.copy);
    if (buttons) *buttons = at;

    if (draw) {
        const RECT all{0, 0, size.cx, size.cy};
        Fill(dc, all, kBorder);
        RECT inner = all;
        InflateRect(&inner, -1, -1);
        Fill(dc, inner, kBackground);
        Fill(dc, {0, 0, Scale(6, dpi), size.cy}, StripeColor(view));
        lines(true);

        const auto button = [&](const Press which, const RECT& rect, const std::wstring& label) {
            if (IsRectEmpty(&rect)) return;
            const bool hot = state.hot == which;
            const bool noted = state.noted == which;
            if (which == Press::Dismiss || hot) Fill(dc, rect, hot ? kButtonHot : kButton);
            if (which != Press::Dismiss) Frame(dc, rect, kBorder);
            const std::wstring& shown = noted ? state.note : label;
            SelectObject(dc, body.value);
            SetTextColor(dc, which == Press::Dismiss || hot || noted ? kText : kDim);
            RECT box = rect;
            DrawTextW(dc, shown.c_str(), static_cast<int>(shown.size()), &box,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        };
        button(Press::Dismiss, at.dismiss, text.button);
        button(Press::Viewer, at.viewer, text.viewer);
        button(Press::Copy, at.copy, text.copy);
    }
    SelectObject(dc, previous);
    return size;
}

struct AlertWindow::State {
    explicit State(AlertOptions given) : options(std::move(given)) {}

    // What is on the window: read together, so one never belongs to another
    // alert than the other.
    struct Told {
        AlertView view;
        Facts facts;
    };

    [[nodiscard]] localization::UiLanguage Language() const {
        return options.language ? options.language() : localization::UiLanguage::English;
    }

    [[nodiscard]] static AlertTimes Times(const Told& told) {
        const std::int64_t now = UnixNowMs();
        return {LocalTime(told.view.first_ms, now), LocalTime(told.view.last_ms, now),
                told.facts.history ? LocalTime(told.facts.history->previous_ms, now, false)
                                   : std::wstring{}};
    }

    [[nodiscard]] AlertText Text(const Told& told) const {
        return Describe(told.view, told.facts, Language(), Times(told));
    }

    static void Run(const std::shared_ptr<State>& state);
    static LRESULT CALLBACK Procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam);

    [[nodiscard]] Told Current() const {
        std::scoped_lock lock(mutex);
        return {model.view(), facts};
    }

    void Raise(HWND window);
    void Resize(HWND window, bool place);
    void Paint(HWND window);
    void Dismiss(HWND window);
    void OpenViewer(HWND window);
    void Copy(HWND window);
    void Note(HWND window, Press button, const wchar_t* zh, const wchar_t* en);
    void Forget();
    void SetHot(HWND window, Press now);

    const AlertOptions options;

    // One lock for the model and for whether a window is up, so a report
    // arriving as the reader dismisses the alert is either on it or raises a
    // new one.
    mutable std::mutex mutex;
    AlertModel model;
    Facts facts;
    HWND window{};
    bool open{};
    bool closing{};
    bool quiet{};  // the last raise was the reader's own
    // Raises asked for, and the last one on the screen: an alert the reader has
    // not been shown yet cannot be dismissed.
    unsigned int raised{};
    unsigned int raised_shown{};

    // The window thread's own.
    AlertButtons buttons;
    PaintState painted;
    bool shown{};
};

AlertWindow::AlertWindow(AlertOptions options)
    : state_(std::make_shared<State>(std::move(options))) {}

Step AlertWindow::Observe(const Report& report, const Event& event) {
    std::scoped_lock lock(state_->mutex);
    const Step step = state_->model.Observe(report);
    Facts& facts = state_->facts;
    if (step.raise) {
        ++state_->raised;
        state_->quiet = false;
        // Another look-up follows, and the program is the one in front now.
        Records records = std::exchange(facts, {}).records;
        if (!step.begins) facts.records = std::move(records);
        if (report.just_now && state_->options.program_in_front) {
            facts.program = state_->options.program_in_front();
        }
    }
    if (state_->model.open()) facts.records.Add(event);
    if (state_->closing || (!step.raise && !step.update)) return step;

    if (!state_->open) {
        if (step.raise) Open();
    } else if (state_->window) {
        PostMessageW(state_->window, step.raise ? kRaise : kChanged, 0, 0);
    }
    return step;
}

void AlertWindow::SetFound(const Facts& found) {
    std::scoped_lock lock(state_->mutex);
    if (!state_->model.open()) return;
    // The records and the program are the alert's own: heard, not looked up.
    Facts heard = std::exchange(state_->facts, found);
    state_->facts.records = std::move(heard.records);
    state_->facts.program = std::move(heard.program);
    if (state_->window) PostMessageW(state_->window, kChanged, 0, 0);
}

void AlertWindow::ShowFromLog(const AlertView& view, const Facts& facts, const bool asked) {
    std::scoped_lock lock(state_->mutex);
    if (state_->closing) return;
    const Step step = state_->model.ShowFromLog(view);
    if (!step.raise && !step.update) return;
    state_->facts = facts;

    if (step.raise) {
        ++state_->raised;
        state_->quiet = asked;
        Open();
    } else if (state_->window) {
        PostMessageW(state_->window, kChanged, 0, 0);
    }
}

bool AlertWindow::ShowAgain() {
    std::scoped_lock lock(state_->mutex);
    if (!state_->open || state_->closing) return false;
    state_->model.ShowAgain();
    ++state_->raised;
    state_->quiet = true;
    if (state_->window) PostMessageW(state_->window, kRaise, 0, 0);
    return true;
}

void AlertWindow::SetSafePower(const supervision::SafePower state, const unsigned int watts) {
    std::scoped_lock lock(state_->mutex);
    if (state_->model.SetSafePower(state, watts) && state_->window) {
        PostMessageW(state_->window, kChanged, 0, 0);
    }
}

// Called with the lock held. A thread that has just been dismissed set `open`
// to false as the last thing it does under the lock, so this join is short.
void AlertWindow::Open() {
    if (thread_.joinable()) thread_.join();
    state_->open = true;
    try {
        thread_ = std::thread([state = state_] { State::Run(state); });
    } catch (...) {
        state_->open = false;
        logging::Error(L"DRIVER ALERT could not be shown: no thread");
    }
}

void AlertWindow::Close() noexcept {
    {
        std::scoped_lock lock(state_->mutex);
        state_->closing = true;
        if (state_->window) PostMessageW(state_->window, kClose, 0, 0);
    }
    if (!thread_.joinable()) return;
    if (WaitForSingleObject(thread_.native_handle(), kCloseWaitMs) == WAIT_OBJECT_0) {
        thread_.join();
    } else {
        thread_.detach();
    }
}

HWND AlertWindow::Window() const noexcept {
    std::scoped_lock lock(state_->mutex);
    return state_->window;
}

bool AlertWindow::Up() const noexcept {
    std::scoped_lock lock(state_->mutex);
    return state_->open;
}

AlertView AlertWindow::View() const {
    return state_->Current().view;
}

Facts AlertWindow::Known() const {
    return state_->Current().facts;
}

void AlertWindow::State::Run(const std::shared_ptr<State>& state) {
    (void)SetThreadDescription(GetCurrentThread(), L"GpuThermalGuard Driver Alert");
    WNDCLASSEXW window_class{sizeof(window_class)};
    window_class.lpfnWndProc = &State::Procedure;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hIcon = LoadIconW(nullptr, IDI_WARNING);
    window_class.lpszClassName = kClassName;
    (void)RegisterClassExW(&window_class);  // once per process; later calls find it there

    // On the monitor the reader is working on, so its DPI is right from the
    // start.
    POINT origin{};
    if (state->options.position) {
        origin = *state->options.position;
    } else {
        MONITORINFO monitor{sizeof(monitor)};
        const HWND front = GetForegroundWindow();
        if (GetMonitorInfoW(MonitorFromWindow(front, MONITOR_DEFAULTTOPRIMARY), &monitor)) {
            origin = {monitor.rcWork.left, monitor.rcWork.top};
        }
    }
    const HWND window =
        CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_APPWINDOW, kClassName,
                        L"GPU Thermal Guard", WS_POPUP, origin.x, origin.y, 10, 10, nullptr,
                        nullptr, window_class.hInstance, state.get());
    const DWORD create_error = window ? ERROR_SUCCESS : GetLastError();

    bool closing = false;
    {
        std::scoped_lock lock(state->mutex);
        closing = state->closing;
        if (window && !closing) {
            state->window = window;
        } else {
            state->open = false;
        }
    }
    if (!window) {
        logging::Error(std::format(L"DRIVER ALERT could not be shown (Win32 {})", create_error));
        return;
    }
    if (closing) {
        DestroyWindow(window);
        return;
    }

    state->shown = false;
    state->painted = {};
    state->Raise(window);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

void AlertWindow::State::Raise(const HWND window_handle) {
    bool asked = false;
    {
        std::scoped_lock lock(mutex);
        raised_shown = raised;
        asked = quiet;
    }
    painted.least_height = 0;
    Resize(window_handle, !shown);
    SetWindowPos(window_handle, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetTimer(window_handle, kTopmostTimer, kTopmostMs, nullptr);
    shown = true;
    if (asked) return;

    FLASHWINFO flash{sizeof(flash), window_handle, FLASHW_TRAY, 5, 0};
    FlashWindowEx(&flash);
    if (options.sound) {
        MessageBeep(Current().view.kind == Kind::Reset ? MB_ICONERROR : MB_ICONWARNING);
    }
}

void AlertWindow::State::Resize(const HWND window_handle, const bool place) {
    const Told told = Current();
    const AlertText text = Text(told);
    SetWindowTextW(window_handle, std::format(L"{} — GPU Thermal Guard", text.title).c_str());

    const HDC dc = GetDC(window_handle);
    if (!dc) return;
    const UINT dpi = GetDpiForWindow(window_handle);
    if (!told.facts.looked) {
        for (const Facts& outcome : Outcomes(told.facts)) {
            const SIZE one =
                PaintAlert(dc, Text({told.view, outcome}), told.view, dpi, painted, false, nullptr);
            painted.least_height = std::max(painted.least_height, static_cast<int>(one.cy));
        }
    }
    const SIZE size = PaintAlert(dc, text, told.view, dpi, painted, false, &buttons);
    painted.least_height = size.cy;
    ReleaseDC(window_handle, dc);

    RECT at{};
    GetWindowRect(window_handle, &at);
    POINT origin{at.left, at.top};
    MONITORINFO monitor{sizeof(monitor)};
    const HMONITOR on = MonitorFromWindow(window_handle, MONITOR_DEFAULTTONEAREST);
    // Top centre: seen at once, and clear of the OSD, which keeps to a corner.
    if (place && !options.position && GetMonitorInfoW(on, &monitor)) {
        const RECT& work = monitor.rcWork;
        origin.x = work.left + (work.right - work.left - size.cx) / 2;
        origin.y = work.top + Scale(48, dpi);
    }
    SetWindowPos(window_handle, nullptr, origin.x, origin.y, size.cx, size.cy,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    InvalidateRect(window_handle, nullptr, FALSE);
}

void AlertWindow::State::Paint(const HWND window_handle) {
    PAINTSTRUCT paint{};
    const HDC dc = BeginPaint(window_handle, &paint);
    if (!dc) return;
    RECT client{};
    GetClientRect(window_handle, &client);
    const HDC memory = CreateCompatibleDC(dc);
    const HBITMAP bitmap = CreateCompatibleBitmap(dc, client.right, client.bottom);

    if (memory && bitmap) {
        const HGDIOBJ previous = SelectObject(memory, bitmap);
        const Told told = Current();
        (void)PaintAlert(memory, Text(told), told.view, GetDpiForWindow(window_handle), painted,
                         true, &buttons);
        BitBlt(dc, 0, 0, client.right, client.bottom, memory, 0, 0, SRCCOPY);
        SelectObject(memory, previous);
    }
    if (bitmap) DeleteObject(bitmap);
    if (memory) DeleteDC(memory);
    EndPaint(window_handle, &paint);
}

void AlertWindow::State::Dismiss(const HWND window_handle) {
    AlertView view;
    {
        std::scoped_lock lock(mutex);
        // The raise is behind this message in the queue.
        if (raised != raised_shown) return;
        view = model.view();
        model.Dismiss();
        window = nullptr;
        open = false;
    }
    // Nothing below takes the lock: a new alert may already be waiting for this
    // thread to end.
    if (options.on_dismissed) options.on_dismissed(view);
    DestroyWindow(window_handle);
}

// GTG is exiting: nothing raises another one. Not done as the window is
// destroyed, because after a dismissal a new alert may hold the lock while it
// waits for this thread.
void AlertWindow::State::Forget() {
    std::scoped_lock lock(mutex);
    window = nullptr;
    open = false;
}

void AlertWindow::State::SetHot(const HWND window_handle, const Press now) {
    if (painted.hot == now) return;
    painted.hot = now;
    InvalidateRect(window_handle, nullptr, FALSE);
}

void AlertWindow::State::OpenViewer(const HWND window_handle) {
    const Told told = Current();
    const auto [from, to] = ViewerRange(told.view, told.facts);
    wchar_t system[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(system, MAX_PATH);
    const std::wstring command = ViewerCommand({system, length}, from, to);
    const bool opened = options.open_viewer ? options.open_viewer(command) : StartViewer(command);
    if (!opened) {
        logging::Error(
            std::format(L"DRIVER ALERT could not open Event Viewer (Win32 {})", GetLastError()));
        Note(window_handle, Press::Viewer, L"無法開啟", L"Could not open");
        return;
    }

    // It has to be readable, so the alert stops putting itself on top of it
    // until it is raised again.
    KillTimer(window_handle, kTopmostTimer);
    SetWindowPos(window_handle, HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    logging::Info(L"DRIVER ALERT opened Event Viewer");
}

void AlertWindow::State::Copy(const HWND window_handle) {
    const Told told = Current();
    std::vector<std::wstring> times;
    for (const Event& event : told.facts.records.first) {
        const SYSTEMTIME at = LocalClock(event.unix_ms);
        times.push_back(std::format(L"{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}", at.wYear,
                                    at.wMonth, at.wDay, at.wHour, at.wMinute, at.wSecond,
                                    at.wMilliseconds));
    }
    const std::wstring text =
        DetailsText(told.view, told.facts, Language(), Times(told), options.product, times);
    if (options.copy ? options.copy(text) : CopyToClipboard(window_handle, text)) {
        Note(window_handle, Press::Copy, L"已複製", L"Copied");
    } else {
        Note(window_handle, Press::Copy, L"複製失敗", L"Copy failed");
    }
}

// In place of the button's own words for a moment.
void AlertWindow::State::Note(const HWND window_handle, const Press button, const wchar_t* zh,
                              const wchar_t* en) {
    painted.noted = button;
    painted.note = Language() == localization::UiLanguage::English ? en : zh;
    SetTimer(window_handle, kNoteTimer, kNoteMs, nullptr);
    InvalidateRect(window_handle, nullptr, FALSE);
}

LRESULT CALLBACK AlertWindow::State::Procedure(const HWND window, const UINT message,
                                               const WPARAM wparam, const LPARAM lparam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(window, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return DefWindowProcW(window, message, wparam, lparam);
    }
    auto* state = reinterpret_cast<State*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!state) return DefWindowProcW(window, message, wparam, lparam);

    const auto on_button = [&](POINT point, const bool screen) {
        if (screen) ScreenToClient(window, &point);
        return state->buttons.At(point);
    };
    const POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};

    switch (message) {
        case kRaise:
            state->Raise(window);
            return 0;
        case kChanged:
            state->Resize(window, false);
            return 0;
        case kClose:
            state->Forget();
            DestroyWindow(window);
            return 0;
        case WM_CLOSE:
            state->Dismiss(window);
            return 0;
        case WM_TIMER:
            if (wparam == kNoteTimer) {
                KillTimer(window, kNoteTimer);
                state->painted.noted = Press::None;
                InvalidateRect(window, nullptr, FALSE);
                return 0;
            }
            SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            return 0;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        // Everything but a button moves it, for a reader it is in the way of.
        case WM_NCHITTEST:
            return on_button(point, true) != Press::None ? HTCLIENT : HTCAPTION;
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
            TrackMouseEvent(&track);
            state->SetHot(window, on_button(point, false));
            return 0;
        }
        case WM_MOUSELEAVE:
            state->SetHot(window, Press::None);
            return 0;
        case WM_LBUTTONUP:
            switch (on_button(point, false)) {
                case Press::Dismiss:
                    state->Dismiss(window);
                    break;
                case Press::Viewer:
                    state->OpenViewer(window);
                    break;
                case Press::Copy:
                    state->Copy(window);
                    break;
                case Press::None:
                    break;
            }
            return 0;
        // Only after the reader brought it to the front themselves.
        case WM_KEYDOWN:
            if (wparam == VK_RETURN || wparam == VK_ESCAPE || wparam == VK_SPACE) {
                state->Dismiss(window);
            }
            return 0;
        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<const RECT*>(lparam);
            SetWindowPos(window, nullptr, suggested->left, suggested->top, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            state->painted.least_height = 0;
            state->Resize(window, false);
            return 0;
        }
        case WM_DISPLAYCHANGE:
            state->Resize(window, true);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            state->Paint(window);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(window, message, wparam, lparam);
    }
}

}  // namespace gtg::drvevent
