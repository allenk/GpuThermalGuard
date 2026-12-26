#include "core/protection.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace gtg {

bool ProtectionController::UpdateWorkingConfig(const ProtectionConfig& config) {
    // MonitorOnly joins Armed as a state a reader can reconfigure from: it is
    // where a fresh install begins, so refusing it would make the first
    // configuration the one setting that cannot be applied.
    if (safe_latched_ ||
        (state_ != ProtectionState::Armed &&
         state_ != ProtectionState::MonitorOnly) ||
        ValidateConfig(config)) {
        return false;
    }
    config_ = config;
    state_ = IsMonitorOnly(config_) ? ProtectionState::MonitorOnly
                                    : ProtectionState::Armed;
    return true;
}

std::optional<std::string> ValidateConfig(const ProtectionConfig& config) {
    if (config.normal_power_w <= 0) {
        return "normal power must be positive";
    }
    if (config.safe_power_w <= 0) {
        return "safe power must be positive";
    }
    // Equal is legal and means monitor-only: nothing to give up, so nothing is
    // ever written. Higher is not, because a "safe" power above the working
    // limit could only ever raise the card on a trip.
    if (config.safe_power_w > config.normal_power_w) {
        return "safe power must not exceed normal power";
    }
    if (config.trigger_temperature_c < 40 || config.trigger_temperature_c > 100) {
        return "trigger temperature must be between 40 and 100 C";
    }
    if (config.predictive_band_c < 1 || config.predictive_band_c > 10) {
        return "predictive band must be between 1 and 10 C";
    }
    if (config.prediction_horizon_s <= 0.0 || config.prediction_horizon_s > 5.0) {
        return "prediction horizon must be in (0, 5] seconds";
    }
    if (config.minimum_rise_c_per_s <= 0.0) {
        return "minimum rise rate must be positive";
    }
    if (config.scheduler_delay_fail_safe_ms < 1) {
        return "scheduler delay fail-safe must be positive";
    }
    if (config.sensor_unavailable_fail_safe_ms < 1) {
        return "sensor unavailable fail-safe must be positive";
    }
    if (config.recovery_stable_ms < 1'000) {
        return "recovery stable duration must be at least one second";
    }
    if (config.recovery_delta_c < 1 ||
        config.recovery_delta_c >= config.trigger_temperature_c) {
        return "recovery delta is invalid";
    }
    return std::nullopt;
}

ProtectionController::ProtectionController(ProtectionConfig config)
    : config_(std::move(config)) {
    if (const auto error = ValidateConfig(config_); error.has_value()) {
        state_ = ProtectionState::Fault;
    } else if (IsMonitorOnly(config_)) {
        state_ = ProtectionState::MonitorOnly;
    }
}

int ProtectionController::recovery_temperature_c() const noexcept {
    return config_.trigger_temperature_c - config_.recovery_delta_c;
}

void ProtectionController::PushSample(const Sample sample) noexcept {
    const auto index = (sample_start_ + sample_count_) % kSampleCapacity;
    if (sample_count_ < kSampleCapacity) {
        samples_[index] = sample;
        ++sample_count_;
        return;
    }

    samples_[sample_start_] = sample;
    sample_start_ = (sample_start_ + 1) % kSampleCapacity;
}

double ProtectionController::CalculateRiseRate(const std::int64_t now_ms) const noexcept {
    double sum_x = 0.0;
    double sum_y = 0.0;
    double sum_xx = 0.0;
    double sum_xy = 0.0;
    std::size_t count = 0;

    for (std::size_t i = 0; i < sample_count_; ++i) {
        const auto& sample = samples_[(sample_start_ + i) % kSampleCapacity];
        if (sample.monotonic_ms < now_ms - kSlopeWindowMs) {
            continue;
        }

        const double x = static_cast<double>(sample.monotonic_ms - now_ms) / 1000.0;
        const double y = static_cast<double>(sample.temperature_c);
        sum_x += x;
        sum_y += y;
        sum_xx += x * x;
        sum_xy += x * y;
        ++count;
    }

    if (count < 4) {
        return 0.0;
    }

    const double n = static_cast<double>(count);
    const double denominator = n * sum_xx - sum_x * sum_x;
    if (std::abs(denominator) < 1e-9) {
        return 0.0;
    }
    return (n * sum_xy - sum_x * sum_y) / denominator;
}

ProtectionDecision ProtectionController::CurrentDecision() const noexcept {
    ProtectionDecision decision;
    decision.state = state_;
    decision.safe_latched = safe_latched_;
    return decision;
}

ProtectionDecision ProtectionController::Trip(
    const TripReason reason,
    const double slope,
    const double predicted) {
    safe_latched_ = true;
    state_ = ProtectionState::SafeLatched;
    recovery_since_ms_.reset();
    predictive_hits_ = 0;

    auto decision = CurrentDecision();
    decision.action = ProtectionAction::ApplySafePower;
    decision.trip_reason = reason;
    decision.rise_c_per_s = slope;
    decision.predicted_temperature_c = predicted;
    return decision;
}

void ProtectionController::ResetPredictor() noexcept {
    predictive_hits_ = 0;
    sample_start_ = 0;
    sample_count_ = 0;
}

ProtectionDecision ProtectionController::ObserveTemperature(
    const std::int64_t monotonic_ms,
    const int temperature_c,
    const std::int64_t scheduler_delay_ms) {
    // MonitorOnly leaves by the same door as Fault, for the opposite reason:
    // not that the guard cannot act, but that there is nothing for it to do.
    // Every path below this line ends in a power write.
    if (state_ == ProtectionState::Fault ||
        state_ == ProtectionState::MonitorOnly) {
        return CurrentDecision();
    }

    // Unknown time is not evidence of cooling or a continuous rising trend.
    // Use the existing telemetry-loss budget rather than accepting arbitrary
    // gaps just because the next read happens to succeed.
    bool discontinuity = sensor_unavailable_since_ms_.has_value();
    if (sample_count_ > 0) {
        const auto& last = samples_[(sample_start_ + sample_count_ - 1) % kSampleCapacity];
        discontinuity = discontinuity || monotonic_ms <= last.monotonic_ms ||
            monotonic_ms - last.monotonic_ms >= config_.sensor_unavailable_fail_safe_ms;
    }
    if (discontinuity) {
        recovery_since_ms_.reset();
        ResetPredictor();
    }
    sensor_unavailable_since_ms_.reset();

    PushSample({monotonic_ms, temperature_c});

    if (!safe_latched_) {
        if (temperature_c >= config_.trigger_temperature_c) {
            return Trip(
                TripReason::HardLimit,
                CalculateRiseRate(monotonic_ms),
                static_cast<double>(temperature_c));
        }

        const double slope = CalculateRiseRate(monotonic_ms);
        const double predicted = static_cast<double>(temperature_c) +
                                 std::max(0.0, slope) * config_.prediction_horizon_s;
        const bool near_limit =
            temperature_c >= config_.trigger_temperature_c - config_.predictive_band_c;
        if (scheduler_delay_ms >= config_.scheduler_delay_fail_safe_ms && near_limit) {
            return Trip(TripReason::SchedulerDelaySafety, slope, predicted);
        }
        const bool predictive_condition =
            near_limit && slope >= config_.minimum_rise_c_per_s &&
            predicted >= static_cast<double>(config_.trigger_temperature_c);

        if (predictive_condition) {
            ++predictive_hits_;
            if (predictive_hits_ >= 2) {
                return Trip(TripReason::PredictedCrossing, slope, predicted);
            }
            state_ = ProtectionState::PreTrip;
        } else {
            predictive_hits_ = 0;
            state_ = ProtectionState::Armed;
        }

        auto decision = CurrentDecision();
        decision.rise_c_per_s = slope;
        decision.predicted_temperature_c = predicted;
        return decision;
    }

    if (temperature_c <= recovery_temperature_c()) {
        if (!recovery_since_ms_.has_value()) {
            recovery_since_ms_ = monotonic_ms;
        }
        if (monotonic_ms - *recovery_since_ms_ >= config_.recovery_stable_ms) {
            state_ = ProtectionState::ReadyToRestore;
        } else {
            state_ = ProtectionState::SafeLatched;
        }
    } else {
        recovery_since_ms_.reset();
        state_ = ProtectionState::SafeLatched;
    }

    return CurrentDecision();
}

ProtectionDecision ProtectionController::SensorUnavailable(
    const std::int64_t monotonic_ms) {
    // MonitorOnly leaves by the same door as Fault, for the opposite reason:
    // not that the guard cannot act, but that there is nothing for it to do.
    // Every path below this line ends in a power write.
    if (state_ == ProtectionState::Fault ||
        state_ == ProtectionState::MonitorOnly) {
        return CurrentDecision();
    }

    recovery_since_ms_.reset();
    predictive_hits_ = 0;

    if (!sensor_unavailable_since_ms_) {
        if (sample_count_ > 0) {
            const auto latest = (sample_start_ + sample_count_ - 1) % kSampleCapacity;
            sensor_unavailable_since_ms_ = samples_[latest].monotonic_ms;
        } else {
            sensor_unavailable_since_ms_ = monotonic_ms;
        }
    }

    if (!safe_latched_ &&
        monotonic_ms - *sensor_unavailable_since_ms_ >=
            config_.sensor_unavailable_fail_safe_ms) {
        return Trip(TripReason::TelemetryLossSafety, 0.0, 0.0);
    }

    state_ = ProtectionState::GpuUnavailable;
    return CurrentDecision();
}

ProtectionDecision ProtectionController::SensorRecovered() {
    sensor_unavailable_since_ms_.reset();
    ResetPredictor();
    recovery_since_ms_.reset();

    // A recovered sensor normally means "put the working limit back". With no
    // headroom there is no limit of ours to put back, and writing the number
    // the card already holds would be a power action taken by a guard that
    // was configured not to take any.
    if (state_ == ProtectionState::MonitorOnly) {
        return CurrentDecision();
    }

    auto decision = CurrentDecision();
    if (safe_latched_) {
        state_ = ProtectionState::SafeLatched;
        decision = CurrentDecision();
        decision.action = ProtectionAction::ApplySafePower;
    } else {
        state_ = ProtectionState::Armed;
        decision = CurrentDecision();
        decision.action = ProtectionAction::ApplyNormalPower;
    }
    return decision;
}

ProtectionDecision ProtectionController::RestorePersistedSafeLatch() {
    // A latch persisted by an earlier configuration that had a safe power, read
    // back under one that does not. Its subject no longer exists: there is no
    // reduced limit to hold, and re-applying `safe == normal` would report the
    // card as protected while writing nothing. The latch is dropped rather
    // than honoured, and the reader is told by the status line, which cannot
    // say `armed` in this state.
    if (state_ == ProtectionState::MonitorOnly) {
        return CurrentDecision();
    }
    safe_latched_ = true;
    state_ = ProtectionState::SafeLatched;
    recovery_since_ms_.reset();
    ResetPredictor();
    auto decision = CurrentDecision();
    decision.action = ProtectionAction::ApplySafePower;
    return decision;
}

ProtectionDecision ProtectionController::DriverReset() {
    // With an invalid configuration there is no safe power to trust, and with
    // no headroom there is none to apply.
    if (state_ == ProtectionState::Fault || state_ == ProtectionState::MonitorOnly) {
        return CurrentDecision();
    }
    driver_reset_ = true;
    ResetPredictor();
    return Trip(TripReason::DriverReset, 0.0, 0.0);
}

ProtectionDecision ProtectionController::RequestRestore(
    const std::int64_t monotonic_ms,
    const int current_temperature_c) {
    if (state_ != ProtectionState::ReadyToRestore ||
        current_temperature_c > recovery_temperature_c()) {
        return CurrentDecision();
    }

    if (sample_count_ == 0) return CurrentDecision();
    const auto last_ms = samples_[(sample_start_ + sample_count_ - 1) % kSampleCapacity].monotonic_ms;
    if (monotonic_ms < last_ms ||
        monotonic_ms - last_ms >= config_.sensor_unavailable_fail_safe_ms) {
        recovery_since_ms_.reset();
        state_ = ProtectionState::SafeLatched;
        return CurrentDecision();
    }

    safe_latched_ = false;
    driver_reset_ = false;
    state_ = ProtectionState::Armed;
    recovery_since_ms_.reset();
    ResetPredictor();

    auto decision = CurrentDecision();
    decision.action = ProtectionAction::ApplyNormalPower;
    return decision;
}

const char* ToString(const ProtectionState state) noexcept {
    switch (state) {
        case ProtectionState::Armed: return "Armed";
        case ProtectionState::MonitorOnly: return "MonitorOnly";
        case ProtectionState::PreTrip: return "PreTrip";
        case ProtectionState::SafeLatched: return "SafeLatched";
        case ProtectionState::ReadyToRestore: return "ReadyToRestore";
        case ProtectionState::GpuUnavailable: return "GpuUnavailable";
        case ProtectionState::Fault: return "Fault";
    }
    return "Unknown";
}

const char* ToString(const ProtectionAction action) noexcept {
    switch (action) {
        case ProtectionAction::None: return "None";
        case ProtectionAction::ApplySafePower: return "ApplySafePower";
        case ProtectionAction::ApplyNormalPower: return "ApplyNormalPower";
    }
    return "Unknown";
}

const char* ToString(const TripReason reason) noexcept {
    switch (reason) {
        case TripReason::None: return "None";
        case TripReason::HardLimit: return "HardLimit";
        case TripReason::PredictedCrossing: return "PredictedCrossing";
        case TripReason::SchedulerDelaySafety: return "SchedulerDelaySafety";
        case TripReason::TelemetryLossSafety: return "TelemetryLossSafety";
        case TripReason::DriverReset: return "DriverReset";
    }
    return "Unknown";
}

}  // namespace gtg
