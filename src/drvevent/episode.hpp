#pragma once

#include <algorithm>
#include <cstdint>

#include "drvevent/classify.hpp"
#include "supervision/safe_power.hpp"

// How single events become an alert. A driver in trouble writes dozens of them
// in a minute; the reader is told once, and again only when something new
// begins or an error becomes a reset.
namespace gtg::drvevent {

// This long without an event ends an episode.
inline constexpr std::int64_t kEpisodeQuietMs = 60'000;
// Safe power is asked for again at most this often while resets keep coming:
// each one can put the card back to its default limit.
inline constexpr std::int64_t kAskAgainMs = 2'000;

struct Report {
    Kind kind{Kind::None};
    std::int64_t unix_ms{};
    // It happened before this start of Windows.
    bool last_session{};
    // Windows itself stopped on it. Written at the next start, about what came
    // before.
    bool crash{};
    // Read as it was written, so what is on the screen now was there then.
    bool just_now{};
    std::uint64_t record{};
};

// What the alert says. Counts and times run from the first report the reader
// has not dismissed.
struct AlertView {
    Kind kind{Kind::None};
    bool last_session{};
    std::int64_t first_ms{};
    std::int64_t last_ms{};
    unsigned int resets{};
    unsigned int errors{};
    supervision::SafePower safe_power{supervision::SafePower::Pending};
    unsigned int safe_power_w{};
    // Read back from the log afterwards, not heard as it happened.
    bool from_log{};
    bool crashed{};  // and Windows stopped with VIDEO_TDR_FAILURE
    std::uint64_t last_record{};
};

struct Step {
    bool raise{};           // show the alert, with its sound
    bool begins{};          // nothing the alert said before applies any more
    bool update{};          // it is up, and what it says changed
    bool ask_safe_power{};
};

class AlertModel {
public:
    Step Observe(const Report& report) noexcept {
        Step step;
        if (report.kind == Kind::None) return step;

        // The distance either way: a clock set back must not merge everything
        // that follows into one old episode.
        const std::int64_t gap = report.unix_ms - last_event_ms_;
        const bool begins = !seen_ || report.last_session != last_session_ ||
                            gap >= kEpisodeQuietMs || gap <= -kEpisodeQuietMs;
        // The crash that ended what an open alert already tells about.
        const bool joins = report.crash && open_ && view_.last_session;
        // Until now the alert said that there is nothing.
        const bool first = open_ && view_.kind == Kind::None;
        if (begins) episode_kind_ = Kind::None;
        step.raise = !joins && (begins || first || report.kind > episode_kind_);
        episode_kind_ = std::max(episode_kind_, report.kind);
        seen_ = true;
        last_session_ = report.last_session;
        last_event_ms_ = report.unix_ms;

        if (step.raise && (!open_ || view_.from_log || view_.last_session != report.last_session)) {
            view_ = {};
            view_.last_session = report.last_session;
            view_.first_ms = view_.last_ms = report.unix_ms;
            step.begins = true;
        }
        open_ = open_ || step.raise;

        if (report.kind == Kind::Reset) {
            const std::int64_t since = report.unix_ms - last_ask_ms_;
            step.ask_safe_power =
                step.raise || !asked_ || since >= kAskAgainMs || since <= -kAskAgainMs;
            if (step.ask_safe_power) {
                asked_ = true;
                last_ask_ms_ = report.unix_ms;
                view_.safe_power = supervision::SafePower::Pending;
            }
        }

        // The log may have given this one already.
        const bool counted =
            view_.from_log && report.record != 0 && report.record <= view_.last_record;
        if (open_ && !counted) {
            view_.kind = std::max(view_.kind, report.kind);
            view_.last_record = report.record;
            if (report.crash) {
                view_.crashed = true;
            } else {
                view_.last_ms = report.unix_ms;
                ++(report.kind == Kind::Reset ? view_.resets : view_.errors);
            }
        }
        step.update = open_ && !step.raise;
        return step;
    }

    // Shows what the log holds. An alert about something heard just now stays;
    // one about the last session is told in full.
    Step ShowFromLog(AlertView found) noexcept {
        Step step;
        const bool completes = open_ && view_.last_session && found.last_session &&
                               found.last_record >= view_.last_record;
        if (open_ && !completes) return step;

        found.from_log = true;
        found.safe_power = view_.safe_power;
        found.safe_power_w = view_.safe_power_w;
        view_ = found;
        step.raise = !open_;
        step.update = open_;
        open_ = true;
        return step;
    }

    // The reader asked for it while it is up: with everything there is to know.
    void ShowAgain() noexcept { view_.from_log = true; }

    // True when the alert is up and says something else now.
    bool SetSafePower(const supervision::SafePower state, const unsigned int watts) noexcept {
        if (view_.safe_power == state && view_.safe_power_w == watts) return false;
        view_.safe_power = state;
        view_.safe_power_w = watts;
        return open_ && view_.kind == Kind::Reset;
    }

    // The reader has read it. The episode goes on: more of the same stays
    // quiet, a new episode or a reset after errors raises it again.
    void Dismiss() noexcept { open_ = false; }

    [[nodiscard]] bool open() const noexcept { return open_; }

    [[nodiscard]] const AlertView& view() const noexcept { return view_; }

private:
    AlertView view_;
    bool open_{false};
    bool seen_{false};
    bool asked_{false};
    bool last_session_{false};
    Kind episode_kind_{Kind::None};
    std::int64_t last_event_ms_{};
    std::int64_t last_ask_ms_{};
};

}  // namespace gtg::drvevent
