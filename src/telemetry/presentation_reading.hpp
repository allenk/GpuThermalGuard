#pragma once

#include <cstdint>
#include <deque>
#include <optional>

#include "telemetry/telemetry_freshness.hpp"
#include "telemetry/telemetry_history.hpp"

namespace gtg::telemetry {

// The reading the OSD shows as "now", as one sample.
//
// GPU readings come from the newest sample with GPU data, as freshness finds
// it. CPU is sampled on the Tray's own tick whether or not NVML answers, so it
// comes from the newest sample that carries it. Taking it from the GPU sample
// left a machine without an NVIDIA GPU with a CPU curve and no CPU number:
// no sample there has a temperature, so there was no sample to read from.
//
// Without a GPU sample -- no NVIDIA GPU, and no temperature among the readings
// Windows gives instead -- every reading comes from its own newest sample in
// the same way, so GPU and VRAM read from Windows still show.
//
// With a GPU sample the caller's stale rule dims the CPU number together with
// the GPU's. Without one nothing would dim a reading, so one `unavailable_ms`
// old or older is not shown at all: an old number must not read as now.
[[nodiscard]] inline std::optional<Sample> PresentationReading(
    const std::deque<Sample>& samples, const Freshness& gpu, const std::uint64_t now_ms,
    const std::uint64_t unavailable_ms = kPresentationUnavailableMs) {
    std::optional<Sample> shown;
    if (gpu.latest_valid_ms) {
        for (auto it = samples.rbegin(); it != samples.rend(); ++it) {
            if (it->monotonic_ms == *gpu.latest_valid_ms) {
                shown = *it;
                break;
            }
        }
    }
    const bool gpu_sample = shown.has_value();

    const auto take_newest = [&](std::optional<double> Sample::* const member) {
        for (auto it = samples.rbegin(); it != samples.rend(); ++it) {
            if (!((*it).*member)) continue;
            if (!gpu_sample) {
                const std::uint64_t age =
                    now_ms >= it->monotonic_ms ? now_ms - it->monotonic_ms : 0;
                if (age >= unavailable_ms) return;
            }
            if (!shown) {
                shown = Sample{};
                shown->monotonic_ms = it->monotonic_ms;
            }
            (*shown).*member = (*it).*member;
            return;
        }
    };
    take_newest(&Sample::cpu_utilization_percent);
    if (!gpu_sample) {
        take_newest(&Sample::power_w);
        take_newest(&Sample::vram_utilization_percent);
        take_newest(&Sample::vram_used_gib);
        take_newest(&Sample::gpu_utilization_percent);
    }
    return shown;
}

}  // namespace gtg::telemetry
