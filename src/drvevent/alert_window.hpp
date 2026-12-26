#pragma once

#include <windows.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "drvevent/alert_text.hpp"
#include "drvevent/episode.hpp"
#include "drvevent/hints.hpp"

// The alert itself: a small window of its own that stays until the reader
// dismisses it. It is not a notification, so quiet time does not hide it, and
// it belongs to the supervisor, which holds no NVML and keeps running when a
// driver reset takes the Tray down.
//
// Its thread and window exist only while it is up. It is always on top, never
// takes the focus, has a taskbar button so a full-screen program cannot bury
// it for good, and plays one warning sound each time it is raised.
//
// Its facts arrive in two steps: what is known as it is raised, and what the
// look-up adds. It has room for the second from the start, so nothing moves
// under the pointer.
namespace gtg::drvevent {

struct AlertOptions {
    std::function<localization::UiLanguage()> language;
    // After the reader dismissed it, with what it said. On the window's thread.
    std::function<void(const AlertView&)> on_dismissed;
    // The file name of the program in front, asked as the alert is raised.
    std::function<std::wstring()> program_in_front;
    // Name and version, for the copied details.
    std::wstring product{L"GPU Thermal Guard"};
    // For tests: where to put it instead of the reader's monitor, and silence.
    std::optional<POINT> position;
    bool sound{true};
    // For tests: instead of starting Event Viewer and writing the clipboard.
    std::function<bool(const std::wstring& command)> open_viewer;
    std::function<bool(const std::wstring& text)> copy;
};

class AlertWindow {
public:
    explicit AlertWindow(AlertOptions options);

    ~AlertWindow() { Close(); }

    AlertWindow(const AlertWindow&) = delete;
    AlertWindow& operator=(const AlertWindow&) = delete;

    // Raises or updates the alert as the model decides. Returns at once: the
    // window is drawn by its own thread.
    Step Observe(const Report& report, const Event& event = {});
    void SetSafePower(supervision::SafePower state, unsigned int watts);
    // What the look-up found out about the alert that is up.
    void SetFound(const Facts& facts);
    // Shows an episode from the log, or that there is none. Does nothing while
    // the alert is about something heard just now. `asked`: the reader did, so
    // there is nothing to startle them with.
    void ShowFromLog(const AlertView& view, const Facts& facts, bool asked);
    // The reader asked for it: brings back the one that is up, with everything
    // there is to know. False when none is.
    bool ShowAgain();
    // Takes it down for good. Waits at most 2 s for its thread.
    void Close() noexcept;

    [[nodiscard]] bool Up() const noexcept;

    // For tests: the window while it is up, and what it says.
    [[nodiscard]] HWND Window() const noexcept;
    [[nodiscard]] AlertView View() const;
    [[nodiscard]] Facts Known() const;

private:
    struct State;

    void Open();

    std::shared_ptr<State> state_;
    std::thread thread_;
};

enum class Press : std::uint8_t { None, Dismiss, Viewer, Copy };

struct AlertButtons {
    RECT dismiss{};
    RECT viewer{};
    RECT copy{};

    [[nodiscard]] Press At(POINT point) const noexcept;
};

struct PaintState {
    Press hot{Press::None};
    // The button that says `note` for a moment instead of its own words.
    Press noted{Press::None};
    std::wstring note;
    int least_height{};
};

// Draws the alert at (0, 0), with its buttons at the bottom of at least
// `least_height`, and returns its size; with `draw` false it only measures.
SIZE PaintAlert(HDC dc, const AlertText& text, const AlertView& view, UINT dpi,
                const PaintState& state, bool draw, AlertButtons* buttons);

// "12:03:16", with the date in front when it was not today; without the seconds
// when they say nothing.
[[nodiscard]] std::wstring LocalTime(std::int64_t unix_ms, std::int64_t now_ms,
                                     bool seconds = true);
[[nodiscard]] std::int64_t UnixNowMs() noexcept;

}  // namespace gtg::drvevent
