#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace gtg {

struct ProtectionConfig {
    int normal_power_w{350};
    int safe_power_w{300};
    int trigger_temperature_c{85};
    bool auto_restore{false};
    int predictive_band_c{3};
    double prediction_horizon_s{1.5};
    double minimum_rise_c_per_s{0.75};
    std::int64_t scheduler_delay_fail_safe_ms{400};
    std::int64_t sensor_unavailable_fail_safe_ms{1'000};
    std::int64_t recovery_stable_ms{30'000};
    int recovery_delta_c{10};
};

[[nodiscard]] std::optional<std::string> ValidateConfig(const ProtectionConfig& config);

// A valid configuration with no headroom. Asked of a config; `HasHeadroom` in
// core/power_envelope.hpp asks the same question of a card.
[[nodiscard]] constexpr bool IsMonitorOnly(const ProtectionConfig& config) noexcept {
    return config.safe_power_w == config.normal_power_w;
}

enum class ProtectionState {
    Armed,
    // Configured with no power to give up: safe == normal. The guard watches
    // and records, and never writes. This is a destination, not a fault --
    // a reader who installed this for the compact dashboard and nothing else
    // is in it deliberately -- but it must never be reported as `Armed`,
    // because what it does when the card gets hot is nothing.
    MonitorOnly,
    PreTrip,
    SafeLatched,
    ReadyToRestore,
    GpuUnavailable,
    Fault,
};

enum class ProtectionAction {
    None,
    ApplySafePower,
    ApplyNormalPower,
};

enum class TripReason {
    None,
    HardLimit,
    PredictedCrossing,
    SchedulerDelaySafety,
    TelemetryLossSafety,
    DriverReset,
};

struct ProtectionDecision {
    ProtectionState state{ProtectionState::Armed};
    ProtectionAction action{ProtectionAction::None};
    TripReason trip_reason{TripReason::None};
    double rise_c_per_s{0.0};
    double predicted_temperature_c{0.0};
    bool safe_latched{false};
};

class ProtectionController final {
public:
    explicit ProtectionController(ProtectionConfig config);

    [[nodiscard]] ProtectionDecision ObserveTemperature(
        std::int64_t monotonic_ms,
        int temperature_c,
        std::int64_t scheduler_delay_ms = 0);
    [[nodiscard]] ProtectionDecision SensorUnavailable(std::int64_t monotonic_ms);
    [[nodiscard]] ProtectionDecision SensorRecovered();
    [[nodiscard]] ProtectionDecision RestorePersistedSafeLatch();
    // The driver reported a reset. Trips from any state that can act, at any
    // temperature, and holds the latch for the reader alone to release: a card
    // that failed at 45 C has nothing to cool down to.
    [[nodiscard]] ProtectionDecision DriverReset();
    [[nodiscard]] ProtectionDecision RequestRestore(
        std::int64_t monotonic_ms,
        int current_temperature_c);

    [[nodiscard]] ProtectionState state() const noexcept { return state_; }
    [[nodiscard]] bool safe_latched() const noexcept { return safe_latched_; }
    // Latched by a driver reset: automatic restore does not apply.
    [[nodiscard]] bool driver_reset_latched() const noexcept {
        return safe_latched_ && driver_reset_;
    }
    [[nodiscard]] int recovery_temperature_c() const noexcept;
    // Owner-thread only; preserve prediction samples and reject safety states.
    [[nodiscard]] bool UpdateWorkingConfig(const ProtectionConfig& config);

private:
    struct Sample {
        std::int64_t monotonic_ms{};
        int temperature_c{};
    };

    static constexpr std::size_t kSampleCapacity = 16;
    static constexpr std::int64_t kSlopeWindowMs = 1'600;

    void PushSample(Sample sample) noexcept;
    [[nodiscard]] double CalculateRiseRate(std::int64_t now_ms) const noexcept;
    [[nodiscard]] ProtectionDecision CurrentDecision() const noexcept;
    [[nodiscard]] ProtectionDecision Trip(TripReason reason, double slope, double predicted);
    void ResetPredictor() noexcept;

    ProtectionConfig config_;
    ProtectionState state_{ProtectionState::Armed};
    bool safe_latched_{false};
    bool driver_reset_{false};
    int predictive_hits_{0};
    std::optional<std::int64_t> recovery_since_ms_;
    std::optional<std::int64_t> sensor_unavailable_since_ms_;
    std::array<Sample, kSampleCapacity> samples_{};
    std::size_t sample_start_{0};
    std::size_t sample_count_{0};
};

[[nodiscard]] const char* ToString(ProtectionState state) noexcept;
[[nodiscard]] const char* ToString(ProtectionAction action) noexcept;
[[nodiscard]] const char* ToString(TripReason reason) noexcept;

}  // namespace gtg
