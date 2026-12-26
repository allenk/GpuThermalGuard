#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

#include "drvevent/alert_window.hpp"
#include "drvevent/lookup.hpp"
#include "drvevent/watcher.hpp"
#include "supervision/driver_events.hpp"

// Puts the parts together: what the driver reports becomes an alert first, then
// a request for safe power, then a note for the next start, and last a look into
// the log for what else there is to say.
//
// A reset is told twice. As it happens there is no time to read, only to save;
// after the restart the same record comes back with how to look into it, once,
// until the reader has dismissed it.
namespace gtg::drvevent {

// An error this old when it is read has nothing to warn about any more. A reset
// always does: the card stays suspect until somebody says otherwise.
inline constexpr std::int64_t kStaleErrorMs = 600'000;

// Safe power not confirmed within this long is said to be so. The driver often
// does not come back after a reset, and then no Tray gets far enough to report
// that its write failed.
inline constexpr std::uint32_t kConfirmMs = 10'000;

// Read later than this, the program in front may be another one by now.
inline constexpr std::int64_t kInFrontMs = 10'000;

// The program in front at a driver event. The System log does not have it, so
// it is kept beside the record it belongs to.
struct EventProgram {
    std::uint64_t record{};
    std::wstring name;
};

struct MonitorOptions {
    const WevtApi* api{};
    std::uint32_t audit_ms{600'000};
    std::uint32_t retry_ms{5'000};
    std::uint32_t confirm_ms{kConfirmMs};
    std::function<std::optional<std::uint64_t>()> load_mark;
    std::function<void(std::uint64_t)> save_mark;
    // Remembers a reset across a restart of GTG or Windows.
    std::function<void()> save_reset;
    // Whether an earlier run left one that nobody has released.
    std::function<bool()> load_reset;
    // The last record the reader has been told how to look into; none on the
    // first run that knows of it, which only sets it: old resets are not news.
    std::function<std::optional<std::uint64_t>()> load_reviewed;
    std::function<void(std::uint64_t)> save_reviewed;
    std::function<EventProgram()> load_program;
    std::function<void(const EventProgram&)> save_program;
    AlertOptions alert;
};

class Monitor final : public supervision::DriverEvents {
public:
    explicit Monitor(MonitorOptions options);

    ~Monitor() override { Stop(); }

    void Start(std::function<void()> ask_safe_power) override;
    void SafePowerChanged(supervision::SafePower state, unsigned int watts) override;
    void ShowLast() override;
    void Stop() noexcept override;

    // For tests.
    [[nodiscard]] AlertWindow& alert() noexcept { return alert_; }

private:
    // Why the log is looked into.
    enum class Purpose {
        Live,     // to complete the alert that is up
        Restart,  // a reset before the last restart is on the alert, or may be
        Asked,    // the reader wants to see the last one
    };

    void OnEvent(const Event& event);
    void OnCaughtUp();
    void LookUp(Purpose purpose);
    void OnFound(Purpose purpose, const Found& found);

    MonitorOptions options_;
    std::function<void()> ask_safe_power_;
    std::int64_t started_ms_{};  // when this Windows started

    std::atomic<std::uint64_t> newest_{};    // the last record handled
    std::atomic<std::uint64_t> reviewed_{};  // the last one looked into
    std::optional<std::uint64_t> start_mark_;  // the watcher's thread only
    std::wstring program_;                     // the same

    // Since when safe power has been waited for, and what to go on saying while
    // a replaced Tray has not reported yet.
    std::mutex power_mutex_;
    std::uint64_t waiting_since_{};
    std::optional<supervision::SafePower> settled_;
    bool held_{};  // a reset nobody has released

    // In this order: each stops before what it calls is gone.
    AlertWindow alert_;
    Lookup lookup_;
    Watcher watcher_;
};

}  // namespace gtg::drvevent
