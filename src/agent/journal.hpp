#pragma once

#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "agent/json_out.hpp"
#include "core/protection.hpp"

// What the guard did and what was done to it since GTG started, for an agent
// that asks what happened. The last 32; the tray log has the rest.
namespace gtg::agent {

inline constexpr std::size_t kJournalSize = 32;

struct Event {
    enum class Kind {
        Trip,
        Restore,
        SettingsChanged,
        TrialStarted,
        TrialEnded,
    };
    enum class By {
        Gtg,
        Person,
        Agent,
        // Restored while Auto Restore was on: the guard or the person at the
        // window, which cannot be told apart from here.
        GtgOrPerson,
    };

    std::chrono::sys_time<std::chrono::milliseconds> at{};
    Kind kind{Kind::Trip};
    By by{By::Gtg};
    // A trip's reason, or why a trial ended.
    std::string why;
    std::optional<int> temperature_c;
    // The working limit in force after it, in watts; safe power for a trip.
    int limit_w{};
    // For a change of the settings.
    ProtectionConfig before;
    ProtectionConfig after;
};

class Journal {
public:
    void Add(Event event) {
        event.at = std::chrono::time_point_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now());
        events_.push_back(std::move(event));
        if (events_.size() > kJournalSize) events_.pop_front();
    }

    [[nodiscard]] const std::deque<Event>& Events() const noexcept { return events_; }

private:
    std::deque<Event> events_;
};

[[nodiscard]] constexpr std::string_view Word(const TripReason reason) noexcept {
    switch (reason) {
        case TripReason::HardLimit:
            return "trigger_temperature";
        case TripReason::PredictedCrossing:
            return "rising_towards_the_trigger";
        case TripReason::SchedulerDelaySafety:
            return "reading_came_late";
        case TripReason::TelemetryLossSafety:
            return "temperature_unreadable";
        case TripReason::DriverReset:
            return "driver_reset";
        case TripReason::None:
            break;
    }
    return "unknown";
}

[[nodiscard]] constexpr std::string_view Word(const Event::Kind kind) noexcept {
    switch (kind) {
        case Event::Kind::Trip:
            return "trip";
        case Event::Kind::Restore:
            return "restore";
        case Event::Kind::SettingsChanged:
            return "settings_changed";
        case Event::Kind::TrialStarted:
            return "trial_started";
        case Event::Kind::TrialEnded:
            return "trial_ended";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::string_view Word(const Event::By by) noexcept {
    switch (by) {
        case Event::By::Gtg:
            return "gtg";
        case Event::By::Person:
            return "person";
        case Event::By::Agent:
            return "agent";
        case Event::By::GtgOrPerson:
            return "gtg_or_person";
    }
    return "unknown";
}

inline void AppendSettings(std::string& out, const ProtectionConfig& config) {
    json::Object object(out);
    object.Integer("working_limit_w", config.normal_power_w);
    object.Integer("safe_power_w", config.safe_power_w);
    object.Integer("trigger_c", config.trigger_temperature_c);
    object.Bool("auto_restore", config.auto_restore);
    object.Close();
}

// Newest first.
[[nodiscard]] inline std::string EventsJson(const Journal& journal) {
    std::string out;
    json::Object root(out);
    root.Key("events").push_back('[');
    const auto& events = journal.Events();
    for (auto event = events.rbegin(); event != events.rend(); ++event) {
        if (event != events.rbegin()) out.push_back(',');
        json::Object entry(out);
        entry.Text("at", std::format("{:%FT%T}Z", event->at));
        entry.Text("kind", Word(event->kind));
        entry.Text("by", Word(event->by));
        if (!event->why.empty()) entry.Text("why", event->why);
        if (event->temperature_c) entry.Integer("temperature_c", *event->temperature_c);
        if (event->kind == Event::Kind::SettingsChanged) {
            AppendSettings(entry.Key("before"), event->before);
            AppendSettings(entry.Key("after"), event->after);
        } else {
            entry.Integer("power_limit_w", event->limit_w);
        }
        entry.Close();
    }
    out.push_back(']');
    root.Close();
    return out;
}

}  // namespace gtg::agent
