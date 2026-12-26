#include "protection/local_protection_worker.hpp"
#include "supervision/supervisor.hpp"
#include "supervision/recovery_policy.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <utility>

#include "core/restore_policy.hpp"
#include "core/working_limit.hpp"
#include "logging/logger.hpp"
#include "nvml/nvml_loader.hpp"
#include "settings/settings.hpp"
#include "timing/protection_thread_policy.hpp"

namespace gtg::protection {
namespace {

constexpr std::int64_t kPollIntervalMs = 200;
constexpr std::int64_t kSafeRetryMs = 2'000;
constexpr std::int64_t kTimingLogIntervalMs = 60'000;

std::int64_t QpcNow() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

std::int64_t QpcFrequency() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceFrequency(&value);
    return value.QuadPart;
}

std::int64_t ToMicroseconds(const std::int64_t ticks,
                            const std::int64_t frequency) noexcept {
    if (ticks <= 0 || frequency <= 0) return 0;
    return (ticks * 1'000'000) / frequency;
}

std::int64_t ToMilliseconds(const std::int64_t ticks,
                            const std::int64_t frequency) noexcept {
    if (frequency <= 0) return 0;
    return (ticks * 1'000) / frequency;
}

HANDLE CreateDeadlineTimer() noexcept {
    constexpr DWORD kTimerAccess = TIMER_MODIFY_STATE | SYNCHRONIZE;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, kTimerAccess);
    if (timer == nullptr) {
        timer = CreateWaitableTimerExW(nullptr, nullptr, 0, kTimerAccess);
    }
    return timer;
}

bool ArmDeadline(const HANDLE timer,
                 const std::int64_t deadline_qpc,
                 const std::int64_t frequency) noexcept {
    const std::int64_t remaining = std::max<std::int64_t>(0, deadline_qpc - QpcNow());
    LARGE_INTEGER due{};
    due.QuadPart = -std::max<std::int64_t>(1, (remaining * 10'000'000) / frequency);
    return SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0) != FALSE;
}

std::wstring Widen(const std::string& value) {
    return {value.begin(), value.end()};
}

void LogTimingSummary(const WorkerSnapshot& snapshot) {
    const auto& wake = snapshot.wake_lateness;
    const auto& read = snapshot.temperature_query;
    const auto& decision = snapshot.decision;
    const auto& intervention = snapshot.intervention;
    const auto& execution = snapshot.execution;
    const auto& publication = snapshot.publication;
    (void)logging::TryInfo(std::format(
        L"protection timing samples={} missed={} wake_missed={} execution_overrun={} "
        L"wake_us[p50={} p95={} p99={} max={}] "
        L"temp_us[p50={} p95={} p99={} max={}] decision_us[p50={} p95={} p99={} max={}] "
        L"intervention_us[p50={} p95={} p99={} max={}] "
        L"execution_us[p50={} p95={} p99={} max={}] "
        L"publish_us[p50={} p95={} p99={} max={}] publish_dropped={} log_dropped={}",
        wake.count, snapshot.missed_deadlines, snapshot.wake_missed_deadlines,
        snapshot.execution_overruns,
        wake.p50_us, wake.p95_us, wake.p99_us, wake.maximum_us,
        read.p50_us, read.p95_us, read.p99_us, read.maximum_us,
        decision.p50_us, decision.p95_us, decision.p99_us, decision.maximum_us,
        intervention.p50_us, intervention.p95_us, intervention.p99_us,
        intervention.maximum_us,
        execution.p50_us, execution.p95_us, execution.p99_us, execution.maximum_us,
        publication.p50_us, publication.p95_us, publication.p99_us,
        publication.maximum_us, snapshot.dropped_publications,
        snapshot.deferred_logs_dropped));
}

}  // namespace

bool NoGpuHere(const nvml::Library& nvml) {
    return nvml.absence() != nvml::Absence::None && supervision::TargetUuid().empty();
}

LocalProtectionWorker::~LocalProtectionWorker() {
    Stop();
}

bool LocalProtectionWorker::Start(ProtectionConfig config, const PersistedLatch persisted) {
    Stop();
    {
        std::scoped_lock lock(snapshot_mutex_);
        snapshot_ = {};
    }
    apply_stage_.store(0);
    permitted_restore_stage_.store(0);
    trial_end_requested_.store(false);
    wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (wake_event_ == nullptr) return false;
    {
        std::scoped_lock lock(snapshot_mutex_);
        snapshot_.running = true;
    }
    stop_requested_.store(false);
    manual_restore_requested_.store(false);
    gpu_absent_.store(false);
    running_.store(true);
    try {
        thread_ = std::thread(&LocalProtectionWorker::Run, this, std::move(config), persisted);
    } catch (...) {
        running_.store(false);
        {
            std::scoped_lock lock(snapshot_mutex_);
            snapshot_.running = false;
        }
        CloseHandle(wake_event_);
        wake_event_ = nullptr;
        return false;
    }
    return true;
}

void LocalProtectionWorker::Stop() noexcept {
    stop_requested_.store(true);
    if (wake_event_ != nullptr) SetEvent(wake_event_);
    if (thread_.joinable()) thread_.join();
    if (wake_event_ != nullptr) CloseHandle(wake_event_);
    wake_event_ = nullptr;
    running_.store(false);
}

void LocalProtectionWorker::RequestManualRestore() noexcept {
    manual_restore_requested_.store(true);
    if (wake_event_ != nullptr) SetEvent(wake_event_);
}

bool LocalProtectionWorker::RequestApply(const ProtectionConfig& config,
                                         const std::int64_t trial_ms) {
    if (!running_.load() || gpu_absent_.load() ||
        apply_stage_.load(std::memory_order_acquire) != 0) {
        return false;
    }
    // An end asked for before this was about the trial this one replaces; one
    // asked for after it ends this one as soon as it has begun.
    trial_end_requested_.store(false);
    apply_config_ = config;
    apply_trial_ms_ = trial_ms;
    apply_stage_.store(1, std::memory_order_release);
    return true; // next ordinary 200 ms tick; never alter the deadline cadence
}

std::optional<LocalProtectionWorker::ApplyCompletion> LocalProtectionWorker::TakeApplyCompletion() {
    if (apply_stage_.load(std::memory_order_acquire) != 2) return std::nullopt;
    auto result = apply_completion_;
    apply_stage_.store(0, std::memory_order_release);
    return result;
}

void LocalProtectionWorker::RequestTrialEnd() noexcept {
    trial_end_requested_.store(true);
}

bool LocalProtectionWorker::RequestPermittedRestore() noexcept {
    if (!running_.load() || gpu_absent_.load() ||
        permitted_restore_stage_.load(std::memory_order_acquire) != 0) {
        return false;
    }
    permitted_restore_stage_.store(1, std::memory_order_release);
    return true;
}

std::optional<LocalProtectionWorker::PermittedRestore>
LocalProtectionWorker::TakePermittedRestore() noexcept {
    if (permitted_restore_stage_.load(std::memory_order_acquire) != 2) return std::nullopt;
    const PermittedRestore outcome = permitted_restore_;
    permitted_restore_stage_.store(0, std::memory_order_release);
    return outcome;
}

WorkerSnapshot LocalProtectionWorker::Snapshot() const {
    std::scoped_lock lock(snapshot_mutex_);
    return snapshot_;
}

void LocalProtectionWorker::Publish(const WorkerSnapshot& snapshot) {
    std::scoped_lock lock(snapshot_mutex_);
    snapshot_ = snapshot;
}

bool LocalProtectionWorker::TryPublish(const WorkerSnapshot& snapshot) {
    std::unique_lock lock(snapshot_mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    snapshot_ = snapshot;
    return true;
}

void LocalProtectionWorker::Run(ProtectionConfig config, const PersistedLatch persisted) noexcept {
    const auto thread_policy = timing::ConfigureProtectionThread(
        L"GpuThermalGuard Protection");
    (void)logging::TryInfo(std::format(
        L"protection thread policy priority=HIGHEST effective={} applied={} error={} "
        L"high_qos={} qos_error={}",
        thread_policy.effective_priority,
        thread_policy.priority_set ? L"true" : L"false",
        thread_policy.priority_error,
        thread_policy.high_qos_set ? L"true" : L"false",
        thread_policy.high_qos_error));

    WorkerSnapshot published;
    published.running = true;
    published.trigger_count = settings::LoadTriggerCount();

    supervision::WriterLease writer_lease;
    if (!writer_lease.acquired()) {
        published.running = false;
        published.error = "GPU protection writer is already owned or access denied";
        Publish(published);
        running_.store(false);
        return;
    }

    nvml::Library nvml;
    if (!nvml.Initialize() || !nvml.BindDeviceByUuid(supervision::TargetUuid()) ||
        !supervision::PinTargetUuid(nvml.bound_uuid())) {
        published.running = false;
        published.error = nvml.last_error();
        if (NoGpuHere(nvml)) {
            WaitForGpu(published);
            return;
        }
        Publish(published);
        running_.store(false);
        (void)logging::TryError(std::format(L"RECOVERY startup NVML failure: {}", Widen(published.error)));
        supervision::RequestRecovery();
        return;
    }
    published.nvml_ready = true;

    ProtectionController controller(config);
    bool safe_limit_verified = false;
    const bool restarting_after_fault = supervision::TakeRecoveryLatch();
    // A driver reset an earlier run heard of. Without a safe power there is
    // nothing to hold, and the note is dropped rather than kept for a
    // configuration it was never about.
    const bool reset_known = supervision::TakeDriverReset() || persisted.driver_reset;
    const bool reset_latch = reset_known && controller.state() == ProtectionState::Armed;
    if (reset_known && !reset_latch) {
        std::wstring ignored;
        (void)settings::SaveDriverResetLatch(false, ignored);
        supervision::ReportSafePower(supervision::SafePower::NotConfigured, 0);
    }
    const bool recovery_latch = persisted.safe || restarting_after_fault || reset_latch;
    if (recovery_latch) {
        if (reset_latch) {
            (void)controller.DriverReset();
            published.last_trip_reason = TripReason::DriverReset;
        } else {
            (void)controller.RestorePersistedSafeLatch();
        }
        published.last_power_action_succeeded =
            nvml.SetBoundPowerLimitWatts(static_cast<unsigned int>(config.safe_power_w));
        safe_limit_verified = published.last_power_action_succeeded;
        if (safe_limit_verified) {
            std::wstring ignored;
            (void)settings::SaveSafeLatch(true, ignored);
        }
        if (!published.last_power_action_succeeded) {
            published.error = nvml.last_error();
            (void)logging::TryError(std::format(
                L"worker failed to restore persisted safe power: {}", Widen(published.error)));
        }
        if (reset_latch) {
            (void)logging::TryWarning(std::format(
                L"driver reset before this start; safe power {} W {} until restored by hand",
                config.safe_power_w, safe_limit_verified ? L"held" : L"NOT verified yet"));
        }
    }
    WorkingLimitCheck working_limit;
    working_limit.Arm();
    // The settings a trial borrows from. Without a trial they are `config`.
    ProtectionConfig saved = config;
    Trial trial;

    HANDLE timer = CreateDeadlineTimer();
    if (timer == nullptr) {
        published.error = "CreateWaitableTimerExW failed";
        Publish(published);
        running_.store(false);
        return;
    }

    const std::int64_t frequency = QpcFrequency();
    const std::int64_t period_ticks = (frequency * kPollIntervalMs) / 1'000;
    std::int64_t next_deadline = QpcNow();
    std::int64_t last_safe_retry_ms = 0;
    RestoreRetryBudget restore_budget;
    std::int64_t last_timing_log_ms = ToMilliseconds(next_deadline, frequency);
    bool sensor_unavailable = false;
    bool safe_episode_counted = recovery_latch;
    supervision::Readiness readiness;
    std::optional<unsigned int> health_power_limit;
    std::int64_t last_health_power_ms = 0;
    std::optional<std::int64_t> missing_since;
    timing::LatencyWindow<512> wake_window;
    timing::LatencyWindow<512> temperature_window;
    timing::LatencyWindow<512> decision_window;
    timing::LatencyWindow<128> intervention_window;
    timing::LatencyWindow<512> execution_window;
    timing::LatencyWindow<512> publication_window;
    const std::uint64_t initial_log_drops = logging::DeferredDroppedCount();

    // Safe power for a decision that asks for it: written, read back, and only
    // then persisted, counted and called protected.
    const auto apply_safe_power = [&](const ProtectionDecision& decision, const bool new_episode,
                                      const std::optional<int> temperature,
                                      const std::int64_t wake_qpc, const std::int64_t now_ms,
                                      const std::int64_t scheduler_delay_ms) {
        if (new_episode) safe_episode_counted = false;
        const std::int64_t action_begin = QpcNow();
        const bool applied =
            nvml.SetBoundPowerLimitWatts(static_cast<unsigned int>(config.safe_power_w));
        const std::int64_t action_end = QpcNow();
        intervention_window.Add(ToMicroseconds(action_end - wake_qpc, frequency));
        published.last_power_action_succeeded = applied;
        safe_limit_verified = applied;
        published.last_trip_reason = decision.trip_reason;
        if (applied) {
            std::wstring ignored;
            (void)settings::SaveSafeLatch(true, ignored);
            if (!safe_episode_counted) {
                ++published.trigger_count;
                ++published.trip_sequence;
                safe_episode_counted = true;
                (void)settings::SaveTriggerCount(published.trigger_count, ignored);
            }
        } else {
            published.error = nvml.last_error();
        }
        last_safe_retry_ms = now_ms;
        (void)logging::TryWarning(
            std::format(L"TRIGGER worker reason={} temp={} C rise={:.2f} C/s predicted={:.1f} C; "
                        L"requested={} W result={} action_us={} wake_delay_ms={}",
                        Widen(ToString(decision.trip_reason)),
                        temperature ? std::to_wstring(*temperature) : L"unavailable",
                        decision.rise_c_per_s, decision.predicted_temperature_c,
                        config.safe_power_w, applied ? L"verified" : L"failed",
                        ToMicroseconds(action_end - action_begin, frequency), scheduler_delay_ms));
    };

    // Puts the saved settings back after a trial, or says why not yet.
    const auto end_trial = [&](const std::optional<int> temperature,
                               const std::int64_t sample_age_ms) {
        const int tried_w = config.normal_power_w;
        const TrialReturn returned = ReturnFromTrial(
            controller, config, saved, temperature, sample_age_ms,
            [&] {
                return nvml.SetBoundPowerLimitWatts(static_cast<unsigned int>(saved.normal_power_w),
                                                    L"local-trial-end");
            },
            [&] {
                published.error = nvml.last_error();
                return nvml.SetBoundPowerLimitWatts(static_cast<unsigned int>(saved.safe_power_w),
                                                    L"local-trial-safe-fallback");
            },
            safe_limit_verified);
        if (returned == TrialReturn::Waiting) return returned;
        trial.Clear();
        published.last_power_action_succeeded =
            returned == TrialReturn::Returned || safe_limit_verified;
        if (returned == TrialReturn::WriteFailed) {
            std::wstring ignored;
            (void)settings::SaveSafeLatch(true, ignored);
        }
        (void)logging::TryInfo(std::format(
            L"TRIAL {} W over; saved limit {} W {}", tried_w, saved.normal_power_w,
            returned == TrialReturn::Returned ? L"verified" : L"NOT verified; safe power asked"));
        return returned;
    };

    std::int64_t last_reading_ms = -1;
    while (!stop_requested_.load()) {
        if (!ArmDeadline(timer, next_deadline, frequency)) {
            published.error = "SetWaitableTimerEx failed";
            break;
        }
        HANDLE handles[]{wake_event_, timer, supervision::DriverResetEvent()};
        const DWORD handle_count = handles[2] != nullptr ? 3U : 2U;
        const DWORD wait = WaitForMultipleObjects(handle_count, handles, FALSE, INFINITE);
        if (stop_requested_.load()) break;
        if (wait >= WAIT_OBJECT_0 + handle_count) {
            published.error = "WaitForMultipleObjects failed";
            break;
        }

        const std::int64_t wake_qpc = QpcNow();
        const std::int64_t wake_lateness_ticks =
            std::max<std::int64_t>(0, wake_qpc - next_deadline);
        wake_window.Add(ToMicroseconds(wake_lateness_ticks, frequency));

        // Before the temperature read: on a driver that has just been reset the
        // read can hang, and the reset itself is reason enough.
        if (supervision::TakeDriverReset()) {
            const bool new_episode = !controller.safe_latched();
            const auto reset = controller.DriverReset();
            if (reset.action == ProtectionAction::ApplySafePower) {
                apply_safe_power(reset, new_episode, std::nullopt, wake_qpc,
                                 ToMilliseconds(wake_qpc, frequency), 0);
                std::wstring ignored;
                (void)settings::SaveDriverResetLatch(true, ignored);
            } else {
                supervision::ReportSafePower(supervision::SafePower::NotConfigured, 0);
            }
        }

        // A press of Restore wakes this thread at once, so it can fall in the
        // millisecond of the reading before it. The controller counts in
        // milliseconds and takes a time that stands still for a broken clock:
        // the cooling time would start again and the press come to nothing. A
        // reading this soon after another one can wait for the next one.
        for (int i = 0; i < 4 && ToMilliseconds(QpcNow(), frequency) <= last_reading_ms; ++i) {
            Sleep(1);
        }

        const std::int64_t read_begin = QpcNow();
        auto temperature = nvml.ReadBoundTemperature();
        const std::int64_t read_end = QpcNow();
        const std::int64_t now_ms = ToMilliseconds(read_end, frequency);
        last_reading_ms = now_ms;
        if (temperature) missing_since.reset();
        else if (!missing_since) missing_since = now_ms;
        const std::int64_t scheduler_delay_ms = ToMilliseconds(
            wake_lateness_ticks + read_end - read_begin, frequency);
        temperature_window.Add(ToMicroseconds(read_end - read_begin, frequency));

        ProtectionDecision decision;
        const std::int64_t decision_begin = QpcNow();
        if (!temperature.has_value()) {
            decision = controller.SensorUnavailable(now_ms);
            sensor_unavailable = true;
            published.error = nvml.last_error();
        } else {
            bool reapply_safe = false;
            if (sensor_unavailable) {
                reapply_safe = controller.SensorRecovered().action ==
                    ProtectionAction::ApplySafePower;
                sensor_unavailable = false;
                working_limit.Arm();
            }
            decision = controller.ObserveTemperature(
                now_ms, *temperature, scheduler_delay_ms);
            if (reapply_safe) decision.action = ProtectionAction::ApplySafePower;
            published.error.clear();
        }
        const std::int64_t decision_end = QpcNow();
        decision_window.Add(ToMicroseconds(decision_end - decision_begin, frequency));

        if (temperature.has_value() &&
            scheduler_delay_ms >= config.scheduler_delay_fail_safe_ms &&
            decision.action != ProtectionAction::ApplySafePower) {
            (void)logging::TryWarning(std::format(
                L"scheduler delay observed delay_ms={} temp={} C; outside active fail-safe "
                L"condition, no power action",
                scheduler_delay_ms, *temperature));
        }

        if (decision.action == ProtectionAction::ApplySafePower) {
            apply_safe_power(decision, !published.safe_latched, temperature, wake_qpc, now_ms,
                             scheduler_delay_ms);
        }

        // A trip ends a trial: whatever restores the card later restores it to
        // the saved limit.
        if (trial.Running() && controller.safe_latched()) {
            (void)logging::TryInfo(
                std::format(L"TRIAL {} W ended by a trip; saved limit {} W applies after it",
                            config.normal_power_w, saved.normal_power_w));
            config = saved;
            trial.Clear();
        }

        if (apply_stage_.load(std::memory_order_acquire) == 1) {
            ApplyCompletion completion;
            completion.trial = apply_trial_ms_ > 0;
            completion.config = apply_config_;
            if (completion.trial) {
                completion.config = saved;
                completion.config.normal_power_w = apply_config_.normal_power_w;
            }
            const auto age = ToMilliseconds(QpcNow() - read_begin, frequency);
            completion.result = ApplyWorkingPower(controller, config, completion.config,
                temperature, age, [&] {
                    const bool ok = nvml.SetBoundPowerLimitWatts(
                        static_cast<unsigned int>(completion.config.normal_power_w), L"local-apply-working");
                    // Diagnostics must not throw between uncertain write and safe fallback.
                    if (!ok) { try { completion.detail = Widen(nvml.last_error()); } catch (...) {} }
                    return ok;
                }, [&] {
                    const bool ok = nvml.SetBoundPowerLimitWatts(
                        static_cast<unsigned int>(config.safe_power_w), L"local-apply-safe-fallback");
                    if (!ok) { try { completion.detail += L"; safe fallback: " + Widen(nvml.last_error()); } catch (...) {} }
                    return ok;
                }, [&] {
                    if (completion.trial) return true; // on loan: nothing to save
                    try { return settings::Save(config, completion.detail); }
                    catch (...) { return false; } // hardware already verified: active, not saved
                });
            if (completion.result.status == ApplyStatus::WriteFailed) {
                safe_limit_verified = completion.result.safe_verified;
                published.last_power_action_succeeded = safe_limit_verified;
                published.error = "Working power Apply failed; safe latch retained";
                std::wstring latch_error;
                if (!settings::SaveSafeLatch(true, latch_error)) completion.detail += L"; " + latch_error;
                decision = controller.RestorePersistedSafeLatch();
                last_safe_retry_ms = 0; // existing verification/counting path handles the new latch
                config = saved;
                trial.Clear();
            } else if (completion.result.status != ApplyStatus::Rejected && completion.trial) {
                trial.Begin(now_ms, apply_trial_ms_);
            } else if (completion.result.status != ApplyStatus::Rejected) {
                saved = config;
                trial.Clear();
                // Nothing is latched here, so a note of an earlier reset is one
                // that monitoring alone could not act on. This is a new choice.
                std::wstring ignored;
                (void)settings::SaveDriverResetLatch(false, ignored);
            }
            (void)logging::TryInfo(std::format(
                L"APPLY working={} W trial_s={} result={} safe_fallback_verified={} detail={}",
                completion.config.normal_power_w, completion.trial ? apply_trial_ms_ / 1000 : 0,
                static_cast<int>(completion.result.status),
                completion.result.safe_verified, completion.detail));
            apply_completion_ = std::move(completion);
            apply_stage_.store(2, std::memory_order_release);
        }

        if (trial_end_requested_.exchange(false)) trial.CallOff(now_ms);
        if (trial.Over(now_ms)) {
            const auto age = ToMilliseconds(QpcNow() - read_begin, frequency);
            if (end_trial(temperature, age) == TrialReturn::WriteFailed) {
                decision = controller.RestorePersistedSafeLatch();
                last_safe_retry_ms = 0;
            }
        }

        restore_budget.ObserveLatch(controller.safe_latched());
        if (temperature.has_value() && !controller.driver_reset_latched() &&
            ShouldAutomaticallyRestore(config.auto_restore, decision.state) &&
            restore_budget.CanAttempt(now_ms)) {
            const auto restore = RestoreWithSafeFallback(controller,
                ToMilliseconds(QpcNow(), frequency), *temperature, safe_limit_verified, [&] {
                    const bool verified = nvml.SetBoundPowerLimitWatts(
                        static_cast<unsigned int>(config.normal_power_w), L"local-auto-normal");
                    restore_budget.BeginAttempt(ToMilliseconds(QpcNow(), frequency));
                    if (!verified && !nvml.last_power_result().retryable) restore_budget.StopRetrying();
                    (void)logging::TryInfo(std::format(
                        L"RESTORE local auto episode={} attempt={}/3 operation={} temp_c={} verified={} stopped={}",
                        restore_budget.episode(), restore_budget.attempts(),
                        nvml.last_power_result().operation_id, *temperature, verified, restore_budget.exhausted()));
                    return verified;
                }, [&] {
                    published.error = nvml.last_error();
                    last_safe_retry_ms = ToMilliseconds(QpcNow(), frequency);
                    return nvml.SetBoundPowerLimitWatts(
                        static_cast<unsigned int>(config.safe_power_w), L"local-auto-safe-fallback");
                });
            decision = restore.decision;
            if (restore.attempted) published.last_power_action_succeeded = restore.verified;
            if (restore.verified) {
                (void)controller.UpdateWorkingConfig(config);  // as for a restore by hand
                safe_episode_counted = false;
                safe_limit_verified = false;
                std::wstring ignored;
                (void)settings::SaveSafeLatch(false, ignored);
                (void)logging::TryInfo(std::format(
                    L"worker automatic restore verified: {} W; trips retained={}; rearmed",
                    config.normal_power_w, published.trigger_count));
            } else if (restore.attempted) {
                if (!safe_limit_verified) published.error = nvml.last_error();
                published.last_power_action_succeeded = safe_limit_verified;
                (void)logging::TryWarning(safe_limit_verified
                    ? L"worker auto restore failed; safe fallback verified; latch retained"
                    : L"worker auto restore failed; safe fallback UNVERIFIED; latch retained");
            }
        }

        // A permitted program presses the reader's button, and only where the
        // reader would be offered it. Refused, it touches nothing: the cooling
        // time, the restore attempts and the latch are as they were.
        const bool permitted_asked = permitted_restore_stage_.load(std::memory_order_acquire) == 1;
        const bool permitted_now = permitted_asked && temperature.has_value() &&
                                   controller.state() == ProtectionState::ReadyToRestore &&
                                   !controller.driver_reset_latched();
        PermittedRestore permitted_outcome = PermittedRestore::Refused;
        if (temperature.has_value() &&
            (manual_restore_requested_.exchange(false) || permitted_now)) {
            restore_budget.ResetForManualRequest();
            const bool was_driver_reset = controller.driver_reset_latched();
            const auto restore = RestoreWithSafeFallback(controller,
                ToMilliseconds(QpcNow(), frequency), *temperature, safe_limit_verified, [&] {
                    const bool verified = nvml.SetBoundPowerLimitWatts(
                        static_cast<unsigned int>(config.normal_power_w), L"local-manual-normal");
                    restore_budget.BeginAttempt(ToMilliseconds(QpcNow(), frequency));
                    if (!verified && !nvml.last_power_result().retryable) restore_budget.StopRetrying();
                    (void)logging::TryInfo(std::format(
                        L"RESTORE local manual episode={} attempt={} operation={} temp_c={} verified={}",
                        restore_budget.episode(), restore_budget.attempts(),
                        nvml.last_power_result().operation_id, *temperature, verified));
                    return verified;
                }, [&] {
                    published.error = nvml.last_error();
                    last_safe_retry_ms = ToMilliseconds(QpcNow(), frequency);
                    return nvml.SetBoundPowerLimitWatts(
                        static_cast<unsigned int>(config.safe_power_w), L"local-manual-safe-fallback");
                });
            decision = restore.decision;
            if (permitted_now && restore.attempted) {
                permitted_outcome =
                    restore.verified ? PermittedRestore::Restored : PermittedRestore::WriteFailed;
            }
            if (restore.verified) {
                // A trial that ended in this trip may have armed a card whose
                // saved settings only monitor.
                (void)controller.UpdateWorkingConfig(config);
                safe_episode_counted = false;
                safe_limit_verified = false;
                std::wstring ignored;
                (void)settings::SaveSafeLatch(false, ignored);
                published.last_power_action_succeeded = true;
                if (was_driver_reset) {
                    (void)settings::SaveDriverResetLatch(false, ignored);
                    supervision::ReportSafePower(supervision::SafePower::Released, 0);
                }
                (void)logging::TryInfo(std::format(
                    L"worker manual restore verified: {} W; trips retained={}; rearmed",
                    config.normal_power_w, published.trigger_count));
            } else if (restore.attempted) {
                if (!safe_limit_verified) published.error = nvml.last_error();
                published.last_power_action_succeeded = safe_limit_verified;
                (void)logging::TryWarning(safe_limit_verified
                    ? L"worker manual restore failed; safe fallback verified; latch retained"
                    : L"worker manual restore failed; safe fallback UNVERIFIED; latch retained");
            }
        }
        if (permitted_asked) {
            permitted_restore_ = permitted_outcome;
            permitted_restore_stage_.store(2, std::memory_order_release);
        }

        if (decision.safe_latched &&
            now_ms - last_safe_retry_ms >= kSafeRetryMs) {
            const auto current_limit = nvml.ReadBoundPowerLimitMillwatts();
            const bool safe_effective = current_limit.has_value() &&
                *current_limit <= static_cast<unsigned int>(config.safe_power_w * 1000);
            if (safe_effective) {
                published.last_power_action_succeeded = true;
                safe_limit_verified = true;
                if (!safe_episode_counted) {
                    std::wstring ignored;
                    (void)settings::SaveSafeLatch(true, ignored);
                    ++published.trigger_count;
                    ++published.trip_sequence;
                    safe_episode_counted = true;
                    (void)settings::SaveTriggerCount(published.trigger_count, ignored);
                    (void)logging::TryWarning(std::format(
                        L"worker deferred safe-power read-back succeeded: {} W; trips={}",
                        config.safe_power_w, published.trigger_count));
                }
            } else {
                published.last_power_action_succeeded = nvml.SetBoundPowerLimitWatts(
                    static_cast<unsigned int>(config.safe_power_w));
                safe_limit_verified = published.last_power_action_succeeded;
                if (!published.last_power_action_succeeded) {
                    published.error = nvml.last_error();
                } else if (!safe_episode_counted) {
                    std::wstring ignored;
                    (void)settings::SaveSafeLatch(true, ignored);
                    ++published.trigger_count;
                    ++published.trip_sequence;
                    safe_episode_counted = true;
                    (void)settings::SaveTriggerCount(published.trigger_count, ignored);
                    (void)logging::TryWarning(std::format(
                        L"worker deferred safe-power verification succeeded: {} W; trips={}",
                        config.safe_power_w, published.trigger_count));
                }
            }
            last_safe_retry_ms = now_ms;
        }

        // After everything that protects: the card may be above the configured
        // limit because a reset or a restart put it back to its default.
        if (temperature.has_value() &&
            working_limit.Due(now_ms, controller.state(), controller.safe_latched())) {
            const auto current_limit = nvml.ReadBoundPowerLimitMillwatts();
            if (current_limit && !ExceedsWorkingLimit(*current_limit, config.normal_power_w)) {
                working_limit.Settled();
            } else if (current_limit) {
                const bool lowered = nvml.SetBoundPowerLimitWatts(
                    static_cast<unsigned int>(config.normal_power_w), L"local-lower-to-working");
                if (lowered)
                    working_limit.Settled();
                else
                    working_limit.Failed(now_ms);
                (void)logging::TryWarning(
                    std::format(L"LIMIT card at {:.0f} W, above the configured {} W; lowered={}{}",
                                *current_limit / 1000.0, config.normal_power_w,
                                lowered ? L"verified" : L"failed",
                                working_limit.GaveUp() ? L"; not trying again" : L""));
            } else {
                working_limit.Failed(now_ms);
            }
        }

        restore_budget.ObserveLatch(controller.safe_latched());
        published.driver_reset_latched = controller.driver_reset_latched();
        published.trial.reset();
        if (trial.Running()) {
            published.trial = TrialSnapshot{config.normal_power_w, saved.normal_power_w,
                                            trial.RemainingMs(now_ms), trial.Sequence()};
        }
        if (published.driver_reset_latched) {
            supervision::ReportSafePower(safe_limit_verified ? supervision::SafePower::Verified
                                                             : supervision::SafePower::Unverified,
                                         static_cast<unsigned int>(config.safe_power_w));
        }
        published.auto_restore_exhausted = controller.safe_latched() && restore_budget.exhausted();
        published.state = decision.safe_latched && !safe_limit_verified
            ? ProtectionState::Fault : decision.state;
        published.safe_latched = decision.safe_latched && safe_limit_verified;
        published.temperature_c = temperature;
        published.rise_c_per_s = decision.rise_c_per_s;
        published.predicted_temperature_c = decision.predicted_temperature_c;
        // Readiness is an observation, never a prerequisite for hard-trip protection.
        // Run after all immediate protection actions; no extra reads before a trip.
        if (now_ms - last_health_power_ms >= 2000) {
            health_power_limit = nvml.ReadBoundPowerLimitMillwatts();
            last_health_power_ms = now_ms;
        }
        const auto health_now_ms = ToMilliseconds(QpcNow(), frequency);
        const bool fresh_temperature = temperature.has_value() &&
            supervision::IsFreshSample(health_now_ms, now_ms);
        supervision::ReportHealth(readiness.Observe(health_now_ms,
            fresh_temperature && health_power_limit.has_value() && *health_power_limit > 0 &&
            (!controller.safe_latched() || (safe_limit_verified &&
                *health_power_limit <= static_cast<unsigned int>(config.safe_power_w * 1000)))),
            fresh_temperature);
        if (missing_since && now_ms - *missing_since >= 5000) {
            (void)logging::TryError(std::format(
                L"RECOVERY sustained temperature failure; fresh process requested: {}", Widen(published.error)));
            supervision::RequestRecovery();
        }
        if (now_ms - last_timing_log_ms >= kTimingLogIntervalMs) {
            published.wake_lateness = wake_window.Summary();
            published.temperature_query = temperature_window.Summary();
            published.decision = decision_window.Summary();
            published.intervention = intervention_window.Summary();
            published.execution = execution_window.Summary();
            published.publication = publication_window.Summary();
            published.deferred_logs_dropped =
                logging::DeferredDroppedCount() - initial_log_drops;
            LogTimingSummary(published);
            last_timing_log_ms = now_ms;
        }
        const std::int64_t publication_begin = QpcNow();
        if (!TryPublish(published)) ++published.dropped_publications;
        publication_window.Add(ToMicroseconds(QpcNow() - publication_begin, frequency));

        const std::int64_t completed = QpcNow();
        execution_window.Add(ToMicroseconds(completed - wake_qpc, frequency));
        const auto cadence = timing::ClassifyCadence(
            next_deadline, wake_qpc, completed, period_ticks);
        published.wake_missed_deadlines += cadence.wake_missed_periods;
        published.execution_overruns += cadence.execution_overrun_periods;
        published.missed_deadlines += cadence.total_missed_periods;
        next_deadline = cadence.next_deadline_ticks;
    }

    // GTG is closing, or the Service takes over: a trial does not outlive the
    // one who would end it.
    if (trial.Running() && !controller.safe_latched()) {
        trial.CallOff(ToMilliseconds(QpcNow(), frequency));
        const std::int64_t read_begin = QpcNow();
        const auto temperature = nvml.ReadBoundTemperature();
        (void)end_trial(temperature, ToMilliseconds(QpcNow() - read_begin, frequency));
    }
    published.trial.reset();

    CancelWaitableTimer(timer);
    CloseHandle(timer);
    published.running = false;
    Publish(published);
    running_.store(false);
}

// A fresh process would find no GPU either, so instead of asking for one this
// reports the heartbeat of a Tray that monitors only, and looks again every
// five seconds. Once NVML binds a device, a fresh Tray takes over to protect it.
void LocalProtectionWorker::WaitForGpu(WorkerSnapshot& published) noexcept {
    constexpr DWORD kHeartbeatMs = 250;
    constexpr ULONGLONG kLookAgainMs = 5'000;
    gpu_absent_.store(true);
    published.running = true;
    published.gpu_absent = true;
    Publish(published);
    (void)logging::TryInfo(
        std::format(L"no NVIDIA GPU; monitoring only: {}", Widen(published.error)));
    bool appeared = false;
    ULONGLONG next_look = GetTickCount64() + kLookAgainMs;
    while (!stop_requested_.load()) {
        supervision::ReportNoGpu();
        if (WaitForSingleObject(wake_event_, kHeartbeatMs) == WAIT_FAILED) break;
        if (appeared || GetTickCount64() < next_look) continue;
        next_look = GetTickCount64() + kLookAgainMs;
        nvml::Library probe;
        if (!probe.Initialize() || !probe.BindDeviceByUuid({})) continue;
        (void)logging::TryInfo(L"an NVIDIA GPU appeared; asking for a fresh Tray to protect it");
        supervision::RequestFreshStart();
        appeared = true;
    }
    published.running = false;
    Publish(published);
    running_.store(false);
}

}  // namespace gtg::protection
