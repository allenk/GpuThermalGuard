// A card, a registry and a supervisor made of variables, for running the
// protection worker's own source without any of them.
//
// What the worker calls is defined here: nvml::Library, the few settings it
// loads and saves, and the supervisor's side of the child process. Included by
// exactly one source of a test program that compiles local_protection_worker.cpp
// and links neither gtg_nvml nor settings.cpp.
#pragma once

#include <windows.h>

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "nvml/nvml_loader.hpp"
#include "protection/local_protection_worker.hpp"
#include "settings/settings.hpp"
#include "supervision/supervisor.hpp"

namespace gtg::stand_ins {

struct Write {
    unsigned int watts{};
    std::wstring context;
};

// Everything the worker can see or change.
struct World {
    std::mutex mutex;
    std::optional<int> temperature{50};
    unsigned int limit_mw{350'000};
    // Writes that will fail from now on, by watts; the card keeps its limit.
    std::vector<unsigned int> refuses;
    bool refuses_for_good{};  // not worth another try
    std::vector<Write> writes;

    std::optional<gtg::ProtectionConfig> stored;
    bool safe_latch{};
    bool driver_reset_latch{};
    unsigned int trigger_count{};

    std::atomic<bool> driver_reset{};
    HANDLE driver_reset_event{CreateEventW(nullptr, FALSE, FALSE, nullptr)};

    void Reset() {
        std::scoped_lock lock(mutex);
        temperature = 50;
        limit_mw = 350'000;
        refuses.clear();
        refuses_for_good = false;
        writes.clear();
        stored.reset();
        safe_latch = false;
        driver_reset_latch = false;
        trigger_count = 0;
        driver_reset.store(false);
        ResetEvent(driver_reset_event);
    }

    void SetTemperature(const std::optional<int> value) {
        std::scoped_lock lock(mutex);
        temperature = value;
    }

    void Refuse(std::vector<unsigned int> watts, const bool for_good = false) {
        std::scoped_lock lock(mutex);
        refuses = std::move(watts);
        refuses_for_good = for_good;
    }

    [[nodiscard]] unsigned int LimitWatts() {
        std::scoped_lock lock(mutex);
        return limit_mw / 1'000U;
    }

    [[nodiscard]] std::size_t WritesOf(const unsigned int watts) {
        std::scoped_lock lock(mutex);
        std::size_t count = 0;
        for (const Write& write : writes) {
            if (write.watts == watts) ++count;
        }
        return count;
    }

    [[nodiscard]] std::optional<gtg::ProtectionConfig> Stored() {
        std::scoped_lock lock(mutex);
        return stored;
    }

    [[nodiscard]] bool SafeLatch() {
        std::scoped_lock lock(mutex);
        return safe_latch;
    }
};

inline World& TheWorld() {
    static World world;
    return world;
}

}  // namespace gtg::stand_ins

// --- What the worker links against --------------------------------------------

namespace gtg::nvml {

Library::~Library() = default;

bool Library::Initialize() {
    initialized_ = true;
    return true;
}

bool Library::BindDeviceByUuid(const std::string&) {
    bound_uuid_ = "GPU-stand-in";
    return true;
}

std::optional<int> Library::ReadBoundTemperature() {
    std::scoped_lock lock(stand_ins::TheWorld().mutex);
    last_error_ = stand_ins::TheWorld().temperature ? "" : "no reading";
    return stand_ins::TheWorld().temperature;
}

std::optional<unsigned int> Library::ReadBoundPowerLimitMillwatts() {
    std::scoped_lock lock(stand_ins::TheWorld().mutex);
    return stand_ins::TheWorld().limit_mw;
}

bool Library::SetBoundPowerLimitWatts(const unsigned int watts, const wchar_t* context) {
    std::scoped_lock lock(stand_ins::TheWorld().mutex);
    stand_ins::TheWorld().writes.push_back({watts, context});
    last_power_result_ = {};
    last_power_result_.requested_mw = watts * 1'000ULL;
    last_power_result_.retryable = !stand_ins::TheWorld().refuses_for_good;
    for (const unsigned int refused : stand_ins::TheWorld().refuses) {
        if (refused != watts) continue;
        last_error_ = "the stand-in refuses this limit";
        return false;
    }
    stand_ins::TheWorld().limit_mw = watts * 1'000U;
    last_power_result_.verified = true;
    return true;
}

}  // namespace gtg::nvml

namespace gtg::settings {

bool Save(const ProtectionConfig& config, std::wstring&) {
    std::scoped_lock lock(stand_ins::TheWorld().mutex);
    stand_ins::TheWorld().stored = config;
    return true;
}

bool SaveSafeLatch(const bool latched, std::wstring&) {
    std::scoped_lock lock(stand_ins::TheWorld().mutex);
    stand_ins::TheWorld().safe_latch = latched;
    return true;
}

bool SaveDriverResetLatch(const bool latched, std::wstring&) {
    std::scoped_lock lock(stand_ins::TheWorld().mutex);
    stand_ins::TheWorld().driver_reset_latch = latched;
    return true;
}

unsigned int LoadTriggerCount() noexcept {
    std::scoped_lock lock(stand_ins::TheWorld().mutex);
    return stand_ins::TheWorld().trigger_count;
}

bool SaveTriggerCount(const unsigned int count, std::wstring&) {
    std::scoped_lock lock(stand_ins::TheWorld().mutex);
    stand_ins::TheWorld().trigger_count = count;
    return true;
}

}  // namespace gtg::settings

namespace gtg::supervision {

bool TakeRecoveryLatch() noexcept {
    return false;
}

void ReportHealth(bool, bool) noexcept {}

void ReportNoGpu() noexcept {}

void RequestRecovery() noexcept {}

void RequestFreshStart() noexcept {}

void ReportSafePower(SafePower, unsigned int) noexcept {}

HANDLE DriverResetEvent() noexcept {
    return stand_ins::TheWorld().driver_reset_event;
}

bool TakeDriverReset() noexcept {
    return stand_ins::TheWorld().driver_reset.exchange(false);
}

std::string TargetUuid() {
    return {};
}

bool PinTargetUuid(const std::string&) noexcept {
    return true;
}

WriterLease::WriterLease() noexcept : acquired_(true) {}

WriterLease::~WriterLease() = default;

}  // namespace gtg::supervision
