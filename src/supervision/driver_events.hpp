#pragma once

#include <functional>

#include "supervision/safe_power.hpp"

namespace gtg::supervision {

// The driver-event listener, as the supervisor sees it. The supervisor starts
// it once it owns the session and tells it what became of the safe power; it
// knows nothing of event logs or windows.
class DriverEvents {
public:
    virtual ~DriverEvents() = default;

    // `ask_safe_power` is called on the listener's own thread, for every reset
    // that has to reach the protection worker, and never after Stop returns.
    virtual void Start(std::function<void()> ask_safe_power) = 0;
    virtual void SafePowerChanged(SafePower state, unsigned int watts) = 0;
    // The reader asked to see the last driver event. Returns at once.
    virtual void ShowLast() = 0;
    virtual void Stop() noexcept = 0;
};

}  // namespace gtg::supervision
