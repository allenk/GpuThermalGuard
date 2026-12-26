#pragma once

#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include "agent/protocol.hpp"
#include "core/protection.hpp"
#include "core/settings_check.hpp"

// What a request may do, decided from what the reader allowed and what the
// card is doing. Pure: the same inputs give the same answer, and nothing here
// writes anything.
//
// The rule behind all of it: an agent may do what a person at GTG's window may
// do, through the same checks, as far as that person has allowed. GTG does not
// judge whether a setting is wise.
namespace gtg::agent {

// Set in GTG's window and kept in HKLM. Everything is off until ticked.
struct Permissions {
    bool read{};
    bool tune{};     // the working limit, inside the range below
    bool protect{};  // safe power, trigger temperature, Auto Restore
    bool release{};  // the Restore button
    // The reader's range for the working limit. Tuning needs one: without it
    // no limit is inside it.
    int minimum_w{};
    int maximum_w{};

    [[nodiscard]] bool Any() const noexcept { return read || tune || protect || release; }

    [[nodiscard]] bool operator==(const Permissions&) const = default;
};

// An update of GTG that the person has agreed to.
enum class UpdateStep {
    None,
    Waiting,     // staged, until a moment when a restart costs nothing
    HandedOver,  // the script has it, or is being given it; GTG exits
};

// The card and the guard, as the Tray sees them on this tick.
struct Situation {
    bool service_owns{};  // the Service holds the card; the Tray only shows it
    bool worker_ready{};
    ProtectionState state{ProtectionState::GpuUnavailable};
    bool held{};
    bool held_for_driver_reset{};
    std::optional<int> temperature_c;
    // The saved settings, never a trial's.
    ProtectionConfig saved;
    // Those settings were saved or applied by the person at least once. Before
    // that they are what GTG proposes for the card.
    bool settled{true};
    CardLimits card;
    bool trial_running{};
    // What the first Apply of an agent replaced, while it can be put back.
    std::optional<ProtectionConfig> before_agent;
    // A change is with the worker, the reader's or another agent's.
    bool change_running{};
    // Since the last change was handed over.
    std::uint64_t since_change_ms{UINT64_MAX};
    UpdateStep update{UpdateStep::None};
};

// Each write is verified by reading back, and a card is not a loudness knob.
inline constexpr std::uint64_t kBetweenChangesMs = 2'000;

enum class Step {
    Refuse,
    Answer,    // read what the dashboard holds
    Try,       // `config`'s working limit for `trial_ms`
    Apply,     // `config`, saved
    EndTrial,  // the saved limit comes back
    Restore,
};

struct Decision {
    Step step{Step::Refuse};
    // For a refusal: a word for the program and a sentence for its reader.
    std::string code;
    std::string message;
    ProtectionConfig config;
    std::int64_t trial_ms{};
    // An Apply that puts back what the agent's first one replaced.
    bool puts_back{};
    // With these settings safe power equals the working limit, so the guard
    // only watches.
    bool stops_protection{};
};

namespace policy_detail {

[[nodiscard]] inline Decision Refuse(const std::string_view code, std::string message) {
    Decision decision;
    decision.code = code;
    decision.message = std::move(message);
    return decision;
}

[[nodiscard]] inline Decision NotAllowed(const std::string_view permission) {
    return Refuse("not_permitted",
                  std::format("The person has not allowed \"{}\". Only they can, in GTG's own "
                              "window: tray icon menu > Agent access.",
                              permission));
}

// Why nothing can be changed now, whatever is asked for.
[[nodiscard]] inline std::optional<Decision> NotNow(const Situation& now) {
    if (now.update == UpdateStep::HandedOver) {
        return Refuse("updating",
                      "GTG is being updated and restarts by itself in a moment. Nothing was "
                      "changed. Try again in a few seconds.");
    }
    if (now.service_owns) {
        return Refuse("service_mode",
                      "The GTG service owns the card. Settings can be changed only while it is "
                      "stopped.");
    }
    if (!now.card.present) return Refuse("no_gpu", "There is no NVIDIA GPU here.");
    if (!now.worker_ready) {
        return Refuse("not_ready", "The protection worker is not running yet. Try again shortly.");
    }
    return std::nullopt;
}

// Why the settings cannot be changed in this state of the card.
[[nodiscard]] inline std::optional<Decision> NotInThisState(const Situation& now) {
    if (now.held) {
        return Refuse("held", now.held_for_driver_reset
                                  ? "The card is held at safe power after a driver reset. "
                                    "Changing settings does not release it; the person does."
                                  : "The card is held at safe power. Changing settings does not "
                                    "release it; see gtg_restore.");
    }
    switch (now.state) {
        case ProtectionState::Armed:
        case ProtectionState::MonitorOnly:
            return std::nullopt;
        case ProtectionState::PreTrip:
            return Refuse("near_trigger",
                          "The card is near its trigger temperature and rising. Try again when it "
                          "is cooler.");
        case ProtectionState::SafeLatched:
        case ProtectionState::ReadyToRestore:
            return Refuse("held", "The card is held at safe power.");
        case ProtectionState::GpuUnavailable:
            return Refuse("gpu_unavailable", "The card cannot be read right now.");
        case ProtectionState::Fault:
            return Refuse("fault", "Safe power could not be verified; GTG keeps retrying.");
    }
    return Refuse("not_ready", "The guard is in a state this version does not know.");
}

[[nodiscard]] inline std::optional<Decision> TooSoon(const Situation& now) {
    if (now.change_running) return Refuse("busy", "Another change is being made. Try again.");
    if (now.since_change_ms < kBetweenChangesMs) {
        return Refuse("too_soon", std::format("One change every {} s. Try again in {} ms.",
                                              kBetweenChangesMs / 1'000,
                                              kBetweenChangesMs - now.since_change_ms));
    }
    return std::nullopt;
}

[[nodiscard]] inline std::optional<Decision> NotTheseSettings(const ProtectionConfig& wanted,
                                                              const CardLimits& card) {
    const SettingsCheck check = CheckSettings(wanted, card);
    switch (check.problem) {
        case SettingsProblem::None:
            return std::nullopt;
        case SettingsProblem::Invalid:
            return Refuse("invalid", check.detail + ".");
        case SettingsProblem::PowerOutsideCard:
            return Refuse("outside_card", std::format("The card takes {} to {} W.",
                                                      card.minimum_mw.value_or(0) / 1'000,
                                                      card.maximum_mw.value_or(0) / 1'000));
        case SettingsProblem::TriggerNotBelowSlowdown:
            return Refuse("trigger_not_below_slowdown",
                          std::format("The trigger must be below {} C, where the firmware itself "
                                      "slows the card down.",
                                      card.slowdown_c.value_or(0)));
        case SettingsProblem::NoGpu:
            return Refuse("no_gpu", "There is no NVIDIA GPU here.");
    }
    return Refuse("invalid", "The settings were refused.");
}

[[nodiscard]] inline bool NearTrigger(const Situation& now, const ProtectionConfig& wanted) {
    if (!now.temperature_c) return false;  // the worker decides on its own reading
    const auto band = [](const ProtectionConfig& config) {
        return config.trigger_temperature_c - config.predictive_band_c;
    };
    return *now.temperature_c >= band(now.saved) || *now.temperature_c >= band(wanted);
}

// The part a trial and an Apply share.
[[nodiscard]] inline Decision Change(const Permissions& allowed, const Situation& now,
                                     const ProtectionConfig& wanted, const Step step) {
    if (auto refusal = NotNow(now)) return *refusal;
    if (auto refusal = NotInThisState(now)) return *refusal;
    if (auto refusal = NotTheseSettings(wanted, now.card)) return *refusal;
    // Safe power equal to the limit leaves the guard nothing to lower the card
    // to. The reader may choose that in the window; tuning alone may not reach
    // it.
    const bool stops = IsMonitorOnly(wanted);
    if (stops && !IsMonitorOnly(now.saved) && !allowed.protect) {
        return Refuse("would_stop_protection",
                      std::format("Safe power is {} W. A working limit equal to it leaves GTG "
                                  "nothing to lower the card to, so it would only watch.",
                                  wanted.safe_power_w));
    }
    if (NearTrigger(now, wanted)) {
        return Refuse("near_trigger",
                      "The card is within the trigger band. Try again when it is cooler.");
    }
    if (auto refusal = TooSoon(now)) return *refusal;

    Decision decision;
    decision.step = step;
    decision.config = wanted;
    decision.stops_protection = stops;
    return decision;
}

[[nodiscard]] inline std::optional<Decision> OutsideRange(const Permissions& allowed,
                                                          const int watts) {
    if (watts >= allowed.minimum_w && watts <= allowed.maximum_w) return std::nullopt;
    return Refuse("outside_range", std::format("The person allows a working limit of {} to {} W.",
                                               allowed.minimum_w, allowed.maximum_w));
}

[[nodiscard]] inline Decision Restore(const Permissions& allowed, const Situation& now) {
    if (!allowed.release) return NotAllowed("Release a hold");
    if (auto refusal = NotNow(now)) return *refusal;
    if (!now.held) {
        if (now.state == ProtectionState::GpuUnavailable || now.state == ProtectionState::Fault) {
            return *NotInThisState(now);
        }
        return Refuse("nothing_held", "The card is not held at safe power.");
    }
    if (now.held_for_driver_reset) {
        return Refuse("driver_reset",
                      "The card is held because its driver was reset. Its temperature says nothing "
                      "about that; restarting Windows is what helps, and only the person releases "
                      "it.");
    }
    switch (now.state) {
        case ProtectionState::ReadyToRestore:
            break;
        case ProtectionState::GpuUnavailable:
            return Refuse("gpu_unavailable", "The card cannot be read right now.");
        case ProtectionState::Fault:
            return Refuse("fault", "Safe power could not be verified; GTG keeps retrying.");
        default:
            return Refuse("not_cool_yet",
                          std::format("The card must stay at or below {} C for {} s first. Nobody "
                                      "can waive that.",
                                      now.saved.trigger_temperature_c - now.saved.recovery_delta_c,
                                      now.saved.recovery_stable_ms / 1'000));
    }
    if (auto refusal = TooSoon(now)) return *refusal;

    Decision decision;
    decision.step = Step::Restore;
    return decision;
}

[[nodiscard]] inline Decision Revert(const Permissions& allowed, const Situation& now) {
    if (!allowed.tune) return NotAllowed("Tune power");
    if (now.trial_running) {
        if (auto refusal = NotNow(now)) return *refusal;
        if (now.change_running) return Refuse("busy", "Another change is being made. Try again.");
        Decision decision;
        decision.step = Step::EndTrial;
        return decision;
    }
    if (!now.before_agent) {
        return Refuse("nothing_to_revert",
                      "No trial is running, and no agent has changed the "
                      "settings since GTG started or the person last did.");
    }

    // What comes back is the person's own setting, so their range for new
    // limits does not apply to it.
    const ProtectionConfig& before = *now.before_agent;
    const bool protection_changes =
        before.safe_power_w != now.saved.safe_power_w ||
        before.trigger_temperature_c != now.saved.trigger_temperature_c ||
        before.auto_restore != now.saved.auto_restore;
    if (protection_changes && !allowed.protect) return NotAllowed("Change protection");
    Decision decision = Change(allowed, now, before, Step::Apply);
    decision.puts_back = decision.step == Step::Apply;
    return decision;
}

}  // namespace policy_detail

[[nodiscard]] inline Decision Decide(const Request& request, const Permissions& allowed,
                                     const Situation& now) {
    using namespace policy_detail;
    switch (request.operation) {
        case Operation::Status:
        case Operation::TopApps:
        case Operation::Hosts:
        case Operation::Events: {
            if (!allowed.read) return NotAllowed("Read");
            Decision decision;
            decision.step = Step::Answer;
            return decision;
        }

        case Operation::Try: {
            if (!allowed.tune) return NotAllowed("Tune power");
            const int watts = static_cast<int>(request.working_limit_w);
            if (auto refusal = OutsideRange(allowed, watts)) return *refusal;
            if (!now.settled) {
                return Refuse("nothing_saved",
                              "GTG has no saved settings on this machine yet, so a trial would "
                              "have no limit to come back to. Use gtg_apply, or let the person "
                              "press Save & Apply once.");
            }
            // An update waits for the running trial, whose time was promised.
            // Without a gap between trials it would wait for ever.
            if (now.trial_running && now.update == UpdateStep::Waiting) {
                return Refuse("update_waiting",
                              "An update of GTG waits for the running trial to end, so another "
                              "one cannot take its place. End it with gtg_revert and try again: "
                              "if the card is cool GTG updates in between, which takes a few "
                              "seconds.");
            }
            ProtectionConfig wanted = now.saved;
            wanted.normal_power_w = watts;
            Decision decision = Change(allowed, now, wanted, Step::Try);
            decision.trial_ms = static_cast<std::int64_t>(request.seconds) * 1'000;
            return decision;
        }

        case Operation::Apply: {
            const bool limit = (request.fields & field::kWorkingLimit) != 0;
            if (limit && !allowed.tune) return NotAllowed("Tune power");
            if ((request.fields & ~field::kWorkingLimit) != 0 && !allowed.protect) {
                return NotAllowed("Change protection");
            }
            // From the saved settings, also during a trial: what is saved is
            // what was asked for, and nothing the trial left behind.
            ProtectionConfig wanted = now.saved;
            if (limit) {
                wanted.normal_power_w = static_cast<int>(request.working_limit_w);
                if (auto refusal = OutsideRange(allowed, wanted.normal_power_w)) return *refusal;
            }
            if ((request.fields & field::kSafePower) != 0) {
                wanted.safe_power_w = static_cast<int>(request.safe_power_w);
            }
            if ((request.fields & field::kTrigger) != 0) {
                wanted.trigger_temperature_c = static_cast<int>(request.trigger_c);
            }
            if ((request.fields & field::kAutoRestore) != 0) {
                wanted.auto_restore = request.auto_restore != 0;
            }
            return Change(allowed, now, wanted, Step::Apply);
        }

        case Operation::Revert:
            return Revert(allowed, now);

        case Operation::Restore:
            return Restore(allowed, now);
    }
    return Refuse("invalid", "GTG does not know this request.");
}

}  // namespace gtg::agent
