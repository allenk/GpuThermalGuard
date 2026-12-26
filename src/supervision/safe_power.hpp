#pragma once

#include <cstdint>

namespace gtg::supervision {

// What became of the safe power a driver reset asked for, as the Tray reports
// it to the supervisor and the alert shows it. Verified is said only after the
// limit was read back.
enum class SafePower : std::int32_t {
    Pending,        // asked for; nothing has confirmed it yet
    Verified,       // written and read back
    Unverified,     // the driver refused it or did not answer; being retried
    NotConfigured,  // monitoring only: there is no safe power to apply
    Service,        // the Service owns the power limit, not this Tray
    Released,       // the reader restored normal power
};

}  // namespace gtg::supervision
