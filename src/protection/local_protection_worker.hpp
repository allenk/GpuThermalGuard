#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <windows.h>

#include "core/protection.hpp"
#include "core/trial.hpp"
#include "core/working_power_apply.hpp"
#include "timing/protection_timing.hpp"

namespace gtg::nvml {
class Library;
}

namespace gtg::protection {

// NVML answered that this machine has no NVIDIA GPU, and this supervisor has
// pinned none: the Tray monitors only. After a GPU was pinned the same answer
// is a driver being reset or reinstalled, and recovery handles it.
[[nodiscard]] bool NoGpuHere(const nvml::Library& nvml);

// A working limit being tried (core/trial.hpp).
struct TrialSnapshot {
    int working_power_w{};
    int saved_power_w{};
    // Zero while the saved limit waits to be put back.
    std::int64_t remaining_ms{};
    std::uint64_t sequence{};

    [[nodiscard]] bool operator==(const TrialSnapshot&) const = default;
};

struct WorkerSnapshot {
    bool running{false};
    bool nvml_ready{false};
    // No NVIDIA GPU here (NoGpuHere): monitoring only, no protection.
    bool gpu_absent{false};
    ProtectionState state{ProtectionState::GpuUnavailable};
    bool safe_latched{false};
    std::optional<int> temperature_c;
    double rise_c_per_s{};
    double predicted_temperature_c{};
    TripReason last_trip_reason{TripReason::None};
    bool last_power_action_succeeded{false};
    bool auto_restore_exhausted{false};
    // Held because the driver was reset: only the reader releases it.
    bool driver_reset_latched{false};
    std::optional<TrialSnapshot> trial;
    unsigned int trigger_count{};
    std::uint64_t trip_sequence{};
    std::uint64_t missed_deadlines{};
    std::uint64_t wake_missed_deadlines{};
    std::uint64_t execution_overruns{};
    std::uint64_t dropped_publications{};
    std::uint64_t deferred_logs_dropped{};
    timing::LatencySummary wake_lateness;
    timing::LatencySummary temperature_query;
    timing::LatencySummary decision;
    timing::LatencySummary intervention;
    timing::LatencySummary execution;
    timing::LatencySummary publication;
    std::string error;
};

// What an earlier run left in force.
struct PersistedLatch {
    bool safe{false};
    bool driver_reset{false};
};

class LocalProtectionWorker final {
public:
    struct ApplyCompletion {
        ApplyResult result;
        ProtectionConfig config;
        std::wstring detail;
        // Asked for as a trial: nothing was saved, whatever the result.
        bool trial{};
    };

    // What became of a restore asked for by someone other than the reader.
    enum class PermittedRestore {
        Refused,      // not cooled, not held, no reading, or held for a driver reset
        Restored,     // the saved limit is written and read back
        WriteFailed,  // still held; safe power was asked for again
    };

    LocalProtectionWorker() = default;
    ~LocalProtectionWorker();

    LocalProtectionWorker(const LocalProtectionWorker&) = delete;
    LocalProtectionWorker& operator=(const LocalProtectionWorker&) = delete;

    [[nodiscard]] bool Start(ProtectionConfig config, PersistedLatch persisted);
    void Stop() noexcept;
    void RequestManualRestore() noexcept;
    // Single UI producer/consumer; owner thread never waits on a UI lock. With
    // a duration it is a trial: only the working limit of `config` is used, it
    // is not saved, and the saved settings come back when it ends.
    [[nodiscard]] bool RequestApply(const ProtectionConfig& config, std::int64_t trial_ms = 0);
    [[nodiscard]] std::optional<ApplyCompletion> TakeApplyCompletion();
    // Ends a running trial as its time would. Nothing happens without one.
    void RequestTrialEnd() noexcept;
    // The reader's restore, asked for by a program the reader allowed to. It is
    // answered on the next tick and never kept: a card that may not be restored
    // then is refused, and nothing about the hold changes. A hold for a driver
    // reset is always refused.
    [[nodiscard]] bool RequestPermittedRestore() noexcept;
    [[nodiscard]] std::optional<PermittedRestore> TakePermittedRestore() noexcept;

    [[nodiscard]] bool IsRunning() const noexcept { return running_.load(); }
    [[nodiscard]] WorkerSnapshot Snapshot() const;

private:
    void Run(ProtectionConfig config, PersistedLatch persisted) noexcept;
    void WaitForGpu(WorkerSnapshot& published) noexcept;
    void Publish(const WorkerSnapshot& snapshot);
    [[nodiscard]] bool TryPublish(const WorkerSnapshot& snapshot);

    std::atomic<bool> running_{false};
    std::atomic<bool> gpu_absent_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> manual_restore_requested_{false};
    std::atomic<bool> trial_end_requested_{false};
    HANDLE wake_event_{nullptr};
    std::thread thread_;
    mutable std::mutex snapshot_mutex_;
    WorkerSnapshot snapshot_;
    std::atomic<int> apply_stage_{0}; // 0 idle, 1 request published, 2 result published
    ProtectionConfig apply_config_;
    std::int64_t apply_trial_ms_{0};
    ApplyCompletion apply_completion_;
    std::atomic<int> permitted_restore_stage_{0};  // as apply_stage_
    PermittedRestore permitted_restore_{PermittedRestore::Refused};
};

}  // namespace gtg::protection
