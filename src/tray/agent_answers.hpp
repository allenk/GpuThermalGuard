#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "agent/journal.hpp"
#include "agent/json_out.hpp"
#include "agent/policy.hpp"
#include "fps/fps_rate.hpp"
#include "hostlog/frame.hpp"
#include "peer/hosts_view.hpp"
#include "peer/protocol.hpp"
#include "protection/local_protection_worker.hpp"
#include "topapp/details.hpp"

// What GTG tells an agent, from what the dashboard already holds.
//
// Every name here was chosen by somebody else -- a program's description, a
// job's title, a host -- and is read by a model, so each passes the same
// cleaning a paired host's name does, and is cut.
namespace gtg::tray::agent_answers {

inline constexpr std::size_t kNameBytes = 96;
inline constexpr std::size_t kMaxJobs = 32;

[[nodiscard]] inline std::string Name(const std::wstring_view text) {
    return peer::wire::EncodeUtf8(peer::CleanName(text), kNameBytes);
}

using Utc = std::chrono::sys_time<std::chrono::milliseconds>;

// When a reading was taken. `id` tells one reading from the next: the time on
// the clock of whoever took it.
struct Taken {
    std::uint64_t id{};
    std::uint64_t age_ms{};
};

// Readings carry a monotonic time, and a reader outside wants UTC. Worked out
// once for each reading, so that asking twice for the same one gives the same
// time, whatever the two clocks do in between.
class UtcOfReading {
public:
    [[nodiscard]] std::optional<Utc> At(const std::optional<Taken>& taken, const Utc now) {
        if (!taken) return std::nullopt;
        if (!known_ || known_->id != taken->id) {
            known_ = Known{taken->id, now - std::chrono::milliseconds(taken->age_ms)};
        }
        return known_->at;
    }

private:
    struct Known {
        std::uint64_t id{};
        Utc at{};
    };

    std::optional<Known> known_;
};

inline void Time(agent::json::Object& object, const std::string_view name,
                 const std::optional<Utc>& at) {
    if (at) {
        std::format_to(std::back_inserter(object.Key(name)), "\"{:%FT%T}Z\"", *at);
    } else {
        object.Null(name);
    }
}

// The rate the dashboard shows for the program in front.
struct FpsReading {
    double rate{};
    // Counted as the program puts frames up, not confirmed on the screen:
    // Vulkan and OpenGL.
    bool presented{};
    Taken taken;
};

// The observer measures twice a second and the dashboard looks as often; one
// this old is from an observer that has stopped.
inline constexpr std::uint64_t kFpsFreshMs = 2'000;

// `now_us` is on the performance counter's clock, as the snapshot's time is.
[[nodiscard]] inline std::optional<FpsReading> FpsNow(const fps::Snapshot& snapshot,
                                                      const std::uint64_t now_us) {
    if (snapshot.status != fps::Status::Ready || snapshot.sampled_at_us == 0) return std::nullopt;
    if (!std::isfinite(snapshot.displayed_fps) || snapshot.displayed_fps < 0.0) return std::nullopt;

    const std::uint64_t age_ms =
        now_us > snapshot.sampled_at_us ? (now_us - snapshot.sampled_at_us) / 1'000 : 0;
    if (age_ms > kFpsFreshMs) return std::nullopt;
    return FpsReading{snapshot.displayed_fps,
                      snapshot.measure == fps::Measure::Presented,
                      {snapshot.sampled_at_us, age_ms}};
}

// The card's readings, all from one look at it.
struct Readings {
    // Nothing when the card could not be read.
    std::optional<Taken> taken;
    std::string gpu_name;
    std::optional<int> temperature_c;
    std::optional<double> power_w;
    // What the card is set to now, whoever set it.
    std::optional<double> power_limit_w;
    std::optional<double> default_limit_w;
    std::optional<double> gpu_load_percent;
    std::optional<double> vram_used_gib;
    std::optional<double> vram_total_gib;
    // Not the card's: from an observer of its own, with a time of its own.
    std::optional<FpsReading> fps;
    unsigned int trips{};
};

struct StatusView {
    std::string version;
    agent::Situation now;
    agent::Permissions allowed;
    Readings card;
    std::optional<Utc> captured_at;
    std::optional<Utc> fps_captured_at;
    std::optional<protection::TrialSnapshot> trial;
    TripReason last_trip{TripReason::None};
};

[[nodiscard]] constexpr std::string_view StateWord(const agent::Situation& now) noexcept {
    if (!now.card.present) return "no_gpu";
    if (!now.service_owns && !now.worker_ready) return "not_ready";
    switch (now.state) {
        case ProtectionState::Armed:
            return "armed";
        case ProtectionState::MonitorOnly:
            return "monitor_only";
        case ProtectionState::PreTrip:
            return "near_trigger";
        case ProtectionState::SafeLatched:
            return "holding_safe_power";
        case ProtectionState::ReadyToRestore:
            return "cooled_awaiting_restore";
        case ProtectionState::GpuUnavailable:
            return "gpu_unavailable";
        case ProtectionState::Fault:
            return "fault";
    }
    return "unknown";
}

// Whether GTG lowers this card when it gets hot, or has done so. Never true
// for a state in which it could not, or has not verified that it did.
[[nodiscard]] constexpr bool Protects(const agent::Situation& now) noexcept {
    if (!now.card.present || (!now.service_owns && !now.worker_ready)) return false;
    return now.state == ProtectionState::Armed || now.state == ProtectionState::PreTrip ||
           (now.held && (now.state == ProtectionState::SafeLatched ||
                         now.state == ProtectionState::ReadyToRestore));
}

[[nodiscard]] inline std::string StatusJson(const StatusView& view) {
    const agent::Situation& now = view.now;
    const auto watts = [](const std::optional<unsigned int> milliwatts) {
        return milliwatts ? std::optional<double>(*milliwatts / 1'000.0) : std::nullopt;
    };

    std::string out;
    agent::json::Object root(out);
    root.Text("gtg", "running");
    root.Text("version", view.version);
    root.Text("state", StateWord(now));
    root.Bool("protected", Protects(now));
    Time(root, "captured_at", view.captured_at);
    // From the same look at the card as the readings below, so that one time
    // is true of them all. The guard's own reading only stands in for a card
    // this window could not read, and then there is no time either.
    const std::optional<int> temperature =
        view.card.taken ? view.card.temperature_c : now.temperature_c;
    if (temperature) {
        root.Integer("temperature_c", *temperature);
    } else {
        root.Null("temperature_c");
    }
    root.Number("power_w", view.card.power_w);
    root.Number("power_limit_w", view.card.power_limit_w);
    root.Number("gpu_load_percent", view.card.gpu_load_percent);
    root.Number("vram_used_gib", view.card.vram_used_gib);
    root.Number("vram_total_gib", view.card.vram_total_gib);

    const std::optional<FpsReading>& fps = view.card.fps;
    root.Number("displayed_fps", fps ? std::optional<double>(fps->rate) : std::nullopt);
    if (fps) {
        root.Text("fps_kind", fps->presented ? "presented" : "displayed");
    } else {
        root.Null("fps_kind");
    }
    Time(root, "fps_captured_at", fps ? view.fps_captured_at : std::nullopt);

    if (now.held) {
        agent::json::Object held(root.Key("held"));
        held.Text("why", now.held_for_driver_reset ? agent::Word(TripReason::DriverReset)
                                                   : agent::Word(view.last_trip));
        held.Integer("safe_power_w", now.saved.safe_power_w);
        held.Bool("only_the_person_can_release_it", now.held_for_driver_reset);
        held.Bool("ready_to_restore",
                  now.state == ProtectionState::ReadyToRestore && !now.held_for_driver_reset);
        held.Close();
    } else {
        root.Null("held");
    }

    agent::AppendSettings(root.Key("settings"), now.saved);
    root.Bool("settings_saved", now.settled);
    if (view.trial) {
        agent::json::Object trial(root.Key("trial"));
        trial.Integer("working_limit_w", view.trial->working_power_w);
        trial.Integer("saved_limit_w", view.trial->saved_power_w);
        trial.Integer("ends_in_s", (view.trial->remaining_ms + 999) / 1'000);
        trial.Close();
    } else {
        root.Null("trial");
    }

    {
        agent::json::Object card(root.Key("card"));
        card.Text("name", peer::wire::EncodeUtf8(
                              std::wstring(view.card.gpu_name.begin(), view.card.gpu_name.end()),
                              kNameBytes));
        card.Number("minimum_w", watts(now.card.minimum_mw));
        card.Number("maximum_w", watts(now.card.maximum_mw));
        card.Number("default_w", view.card.default_limit_w);
        if (now.card.slowdown_c) {
            card.Integer("slowdown_c", *now.card.slowdown_c);
        } else {
            card.Null("slowdown_c");
        }
        card.Close();
    }
    {
        agent::json::Object allowed(root.Key("you_may"));
        allowed.Bool("read", view.allowed.read);
        allowed.Bool("tune_power", view.allowed.tune);
        if (view.allowed.tune) {
            allowed.Integer("minimum_w", view.allowed.minimum_w);
            allowed.Integer("maximum_w", view.allowed.maximum_w);
        }
        allowed.Bool("change_protection", view.allowed.protect);
        allowed.Bool("release_a_hold", view.allowed.release);
        allowed.Close();
    }
    root.Integer("trips", view.card.trips);
    if (now.service_owns) {
        root.Text("note",
                  "The GTG service protects the card. Settings can be changed only while it is "
                  "stopped.");
    } else if (now.state == ProtectionState::MonitorOnly && now.worker_ready) {
        root.Text("note",
                  "Safe power equals the working limit, so GTG only watches: it would not lower "
                  "the card when it gets hot.");
    }
    root.Close();
    return out;
}

// A supervised command line and what it holds.
struct Job {
    std::wstring title;
    std::uint32_t processes{};
    std::array<std::optional<double>, topapp::kColumnCount> values;
};

inline constexpr std::array<std::string_view, topapp::kColumnCount> kColumnKeys{
    "gpu", "vram", "cpu", "ram", "network"};
inline constexpr std::array<std::string_view, topapp::kColumnCount> kColumnUnits{
    "percent", "MiB", "percent", "MiB", "KiB_per_second"};

// A column's value in the unit it is given in.
[[nodiscard]] constexpr double InUnit(const std::size_t column, const double value) noexcept {
    switch (static_cast<topapp::Column>(column)) {
        case topapp::Column::Vram:
        case topapp::Column::Ram:
            return value / (1024.0 * 1024.0);
        case topapp::Column::Network:
            return value / 1024.0;
        case topapp::Column::Gpu:
        case topapp::Column::Cpu:
            break;
    }
    return value;
}

[[nodiscard]] inline std::string TopAppsJson(const topapp::Details& details,
                                             const std::span<const Job> jobs) {
    std::string out;
    agent::json::Object root(out);
    if (details.paused) {
        root.Text("note", "GTG paused looking at the apps because this machine is too busy.");
    }
    {
        agent::json::Object records(root.Key("records"));
        for (std::size_t c = 0; c < topapp::kColumnCount; ++c) {
            const auto column = static_cast<topapp::Column>(c);
            const bool measured = (details.measured & topapp::Bit(column)) != 0;
            agent::json::Object record(records.Key(kColumnKeys[c]));
            record.Text("unit", kColumnUnits[c]);
            record.Bool("measured", measured);
            if (measured && details.totals[c] > 0.0) {
                record.Number("total", InUnit(c, details.totals[c]));
            }
            record.Key("apps").push_back('[');
            bool first = true;
            if (measured) {
                for (const std::size_t row :
                     topapp::Ranked(details, column, topapp::kDetailsRows)) {
                    const topapp::DetailsRow& app = details.rows[row];
                    if (!first) out.push_back(',');
                    first = false;
                    agent::json::Object entry(out);
                    entry.Text("name", Name(app.name));
                    entry.Integer("processes", app.processes);
                    entry.Integer("largest_pid", app.representatives[c].pid);
                    entry.Number("amount", InUnit(c, *app.values[c]));
                    entry.Close();
                }
            }
            out.push_back(']');
            record.Close();
        }
        records.Close();
    }

    root.Key("supervised_jobs").push_back('[');
    const std::size_t shown = (std::min)(jobs.size(), kMaxJobs);
    for (std::size_t i = 0; i < shown; ++i) {
        if (i != 0) out.push_back(',');
        agent::json::Object entry(out);
        entry.Text("title", Name(jobs[i].title));
        entry.Integer("processes", jobs[i].processes);
        for (std::size_t c = 0; c < topapp::kColumnCount; ++c) {
            if (!jobs[i].values[c]) continue;
            entry.Number(std::string(kColumnKeys[c]) + "_" + std::string(kColumnUnits[c]),
                         InUnit(c, *jobs[i].values[c]));
        }
        entry.Close();
    }
    out.push_back(']');
    root.Close();
    return out;
}

// In wire order.
inline constexpr std::array<std::string_view, peer::kRecords> kRecordUnits{
    "C", "W", "percent", "percent", "percent", "percent", "fps", "bytes_per_second"};

// The frame the Hosts log would write now, so that the two say the same of the
// same moment. `read_at` is when its table was read from the link; the frame's
// own time is the one `presence` and `heard_ms_ago` are reckoned at.
[[nodiscard]] inline std::string HostsJson(const hostlog::Frame& frame,
                                           const std::optional<Utc>& read_at) {
    std::string out;
    agent::json::Object root(out);
    root.Bool("hosts_is_on", frame.enabled);
    root.Text("status", hostlog::frame_detail::StatusText(frame.status));
    root.Bool("table_complete", frame.table_complete);
    Time(root, "captured_at", frame.table_complete ? read_at : std::nullopt);
    Time(root, "evaluated_at", frame.captured_at);
    root.Key("hosts").push_back('[');
    // Part of a list would read as the rest having been unpaired.
    const std::size_t count = frame.table_complete ? frame.hosts.size() : 0;
    for (std::size_t i = 0; i < count; ++i) {
        const hostlog::Host& host = frame.hosts[i];
        const peer::HostState* state = host.state ? &*host.state : nullptr;
        const std::string id = hostlog::frame_detail::Hex16(host.id);
        const std::string name = Name(host.name);
        if (i != 0) out.push_back(',');
        agent::json::Object entry(out);
        entry.Text("id", id);
        entry.Text("name", name.empty() ? "Host-" + id : name);
        entry.Text("presence",
                   hostlog::frame_detail::PresenceText(peer::PresenceAt(host.heard, frame.now_ms)));
        if (host.heard.state_ms) {
            const std::uint64_t at = *host.heard.state_ms;
            entry.Integer("heard_ms_ago",
                          static_cast<std::int64_t>(frame.now_ms > at ? frame.now_ms - at : 0));
        } else {
            entry.Null("heard_ms_ago");
        }
        // The host's own word that its readings are old. Nothing received is
        // as old as it gets.
        entry.Bool("stale", state == nullptr || state->stale);
        if (state != nullptr) {
            entry.Text("version", std::format("{}.{}.{}", state->version[0], state->version[1],
                                              state->version[2]));
            entry.Text("protection", hostlog::frame_detail::ProtectionText(state->protection));
            agent::json::Object records(entry.Key("records"));
            for (std::size_t r = 0; r < peer::kRecords; ++r) {
                const peer::RecordState& record = state->records[r];
                if (!record.value) continue;
                agent::json::Object reading(records.Key(hostlog::frame_detail::kRecordKeys[r]));
                reading.Number(
                    r == static_cast<std::size_t>(peer::Record::Network) ? "received" : "value",
                    static_cast<double>(*record.value));
                if (record.value2) reading.Number("sent", static_cast<double>(*record.value2));
                reading.Text("unit", kRecordUnits[r]);
                reading.Bool("raised", record.raised);
                reading.Bool("alarm", record.alarm);
                reading.Close();
            }
            records.Close();
        }
        entry.Close();
    }
    out.push_back(']');
    root.Close();
    return out;
}

}  // namespace gtg::tray::agent_answers
