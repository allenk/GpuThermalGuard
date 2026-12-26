#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>

#include "core/protection.hpp"
#include "core/working_power_apply.hpp"

// A working limit on loan.
//
// Finding the right limit for a job means trying several, and whoever tries
// them can stop in the middle. So a trial is never the setting: it has an end,
// it is never saved, and the saved limit comes back at its end, when it is
// called off, and on any trip -- a restore after a trip goes to the saved
// limit, not to the one being tried.
namespace gtg {

// Owned by the protection thread, on its own clock.
class Trial {
public:
    void Begin(const std::int64_t now_ms, const std::int64_t duration_ms) noexcept {
        running_ = true;
        ends_ms_ = now_ms + duration_ms;
        ++sequence_;
    }

    // Over from now on; the saved limit is still to be put back.
    void CallOff(const std::int64_t now_ms) noexcept { ends_ms_ = std::min(ends_ms_, now_ms); }

    // The saved limit is in force again, or the card is held at safe power.
    void Clear() noexcept { running_ = false; }

    [[nodiscard]] bool Running() const noexcept { return running_; }

    [[nodiscard]] bool Over(const std::int64_t now_ms) const noexcept {
        return running_ && now_ms >= ends_ms_;
    }

    [[nodiscard]] std::int64_t RemainingMs(const std::int64_t now_ms) const noexcept {
        return running_ ? std::max<std::int64_t>(0, ends_ms_ - now_ms) : 0;
    }

    // Counts trials, so a reader can tell a new one from the one it knew.
    [[nodiscard]] std::uint64_t Sequence() const noexcept { return sequence_; }

private:
    bool running_{false};
    std::int64_t ends_ms_{0};
    std::uint64_t sequence_{0};
};

enum class TrialReturn {
    Waiting,      // not now: hot, held, or no reading; ask again on the next tick
    Returned,     // written and read back
    WriteFailed,  // the write could not be verified; safe power was asked for
};

// Puts the saved settings back. Lowering the card needs only a state that may
// be configured: it takes power away, so a warm card is no reason to wait.
// Raising it is an Apply like any other and meets Apply's conditions.
//
// Called only by the protection owner, after its current safety decision.
template <typename Writer, typename SafeWriter>
TrialReturn ReturnFromTrial(ProtectionController& controller, ProtectionConfig& active,
                            const ProtectionConfig& saved, const std::optional<int> temperature,
                            const std::int64_t sample_age_ms, Writer&& writer,
                            SafeWriter&& safe_writer, bool& safe_verified) {
    if (saved.normal_power_w > active.normal_power_w) {
        const ApplyResult raised = ApplyWorkingPower(
            controller, active, saved, temperature, sample_age_ms, std::forward<Writer>(writer),
            std::forward<SafeWriter>(safe_writer), [] { return true; });
        if (raised.status == ApplyStatus::Rejected) return TrialReturn::Waiting;
        if (raised.status == ApplyStatus::WriteFailed) {
            safe_verified = raised.safe_verified;
            active = saved;
            return TrialReturn::WriteFailed;
        }
        return TrialReturn::Returned;
    }

    auto candidate = controller;
    if (!candidate.UpdateWorkingConfig(saved)) return TrialReturn::Waiting;
    if (!writer()) {
        // As for an Apply: a card that does not take a limit is a card that
        // cannot be protected at that limit.
        (void)controller.RestorePersistedSafeLatch();
        safe_verified = safe_writer();
        active = saved;
        return TrialReturn::WriteFailed;
    }
    controller = candidate;
    active = saved;
    return TrialReturn::Returned;
}

}  // namespace gtg
