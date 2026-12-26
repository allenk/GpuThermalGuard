#pragma once

#include <cstdint>

#include "core/protection.hpp"

namespace gtg {

// A reset or a restart puts the card back to its default limit, which can be
// above the one the reader configured. Only ever lowers: a card held below the
// configured limit was put there by someone, and raising it is Apply's job.
[[nodiscard]] constexpr bool ExceedsWorkingLimit(const unsigned int limit_mw,
                                                 const int working_w) noexcept {
    return working_w > 0 && limit_mw > static_cast<unsigned int>(working_w) * 1'000U;
}

// When to look: once after a start and once after telemetry comes back, while
// nothing is latched. A write that cannot be verified is tried three times, two
// seconds apart, and then left alone.
class WorkingLimitCheck {
public:
    void Arm() noexcept {
        due_ = true;
        attempts_ = 0;
        last_attempt_ms_ = 0;
    }

    // Armed only: monitoring alone never writes, and a latched card is held at
    // safe power, below this limit.
    [[nodiscard]] bool Due(const std::int64_t now_ms, const ProtectionState state,
                           const bool safe_latched) const noexcept {
        return due_ && state == ProtectionState::Armed && !safe_latched &&
               (attempts_ == 0 || now_ms - last_attempt_ms_ >= 2'000);
    }

    void Settled() noexcept { due_ = false; }

    void Failed(const std::int64_t now_ms) noexcept {
        last_attempt_ms_ = now_ms;
        if (++attempts_ >= 3) due_ = false;
    }

    [[nodiscard]] bool GaveUp() const noexcept { return !due_ && attempts_ >= 3; }

private:
    bool due_{false};
    int attempts_{0};
    std::int64_t last_attempt_ms_{0};
};

}  // namespace gtg
