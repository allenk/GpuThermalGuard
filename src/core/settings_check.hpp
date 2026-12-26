#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "core/protection.hpp"

// What a requested set of protection settings must satisfy before it is handed
// to the protection worker, whoever asks: the window's Save & Apply and a
// permitted agent go through this one function, so neither can be given a
// setting the other would be refused.
//
// The worker checks again, against the state of the card at that moment
// (ApplyWorkingPower). This is about the numbers alone.
namespace gtg {

// What the card says about itself. A value the card does not report limits
// nothing here, as in the window.
struct CardLimits {
    bool present{true};
    std::optional<unsigned int> minimum_mw;
    std::optional<unsigned int> maximum_mw;
    // Where the firmware begins throttling.
    std::optional<unsigned int> slowdown_c;
};

enum class SettingsProblem {
    None,
    Invalid,                  // ValidateConfig refuses it; `detail` says why
    PowerOutsideCard,         // working or safe power outside the card's range
    TriggerNotBelowSlowdown,  // the firmware would act first
    NoGpu,                    // nothing here to apply them to
};

struct SettingsCheck {
    SettingsProblem problem{SettingsProblem::None};
    std::string detail;

    [[nodiscard]] bool Ok() const noexcept { return problem == SettingsProblem::None; }
};

[[nodiscard]] inline SettingsCheck CheckSettings(const ProtectionConfig& requested,
                                                 const CardLimits& card) {
    if (auto error = ValidateConfig(requested)) {
        return {SettingsProblem::Invalid, std::move(*error)};
    }

    if (card.minimum_mw && card.maximum_mw) {
        const auto inside = [&](const int watts) {
            const auto milliwatts = static_cast<std::uint64_t>(watts) * 1'000U;
            return milliwatts >= *card.minimum_mw && milliwatts <= *card.maximum_mw;
        };
        if (!inside(requested.normal_power_w) || !inside(requested.safe_power_w)) {
            return {SettingsProblem::PowerOutsideCard, {}};
        }
    }

    // The ceiling is the firmware's slowdown point, not its maximum operating
    // temperature. At or above slowdown a trigger cannot pre-empt anything --
    // the firmware is already throttling -- and pre-empting it is the whole
    // premise of this tool. That does permit a trigger above the vendor's
    // stated maximum operating temperature; it is the owner's decision.
    if (card.slowdown_c && requested.trigger_temperature_c >= static_cast<int>(*card.slowdown_c)) {
        return {SettingsProblem::TriggerNotBelowSlowdown, {}};
    }

    if (!card.present) return {SettingsProblem::NoGpu, {}};
    return {};
}

}  // namespace gtg
