#pragma once

// Which GPU the top-app sampler reads per app, and what Details measures its
// VRAM column against. The rules only: the queries are in sampler.cpp.

#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <string>

#include "wingpu/d3dkmt.hpp"

namespace gtg::topapp {

struct GpuAdapter {
    // Where the adapter was found, for the log.
    enum class Source { Nvidia, Windows };

    Source source{Source::Nvidia};
    // As PDH spells it in instance names.
    std::wstring luid;
    // What Details measures VRAM against: the same total the VRAM record
    // shows. Zero when unknown, and then there is no VRAM column.
    std::uint64_t memory_bytes{};
    // An adapter sharing system memory (wingpu::SharesSystemMemory). An app's
    // VRAM on it is what it holds in dedicated and in shared memory -- Task
    // Manager's two columns, added -- because the record counts every segment
    // there too.
    bool shared_memory{};
    // Whether Windows calls it integrated, for the log; nothing when unknown.
    std::optional<bool> integrated;
};

// PDH's spelling of an adapter LUID in its instance names.
[[nodiscard]] inline std::wstring PdhLuid(const std::int32_t high, const std::uint32_t low) {
    return std::format(L"0x{:08x}_0x{:08x}", static_cast<std::uint32_t>(high), low);
}

enum class AdapterSource { Nvidia, Windows, None };

// One NVIDIA adapter: that one, the card GTG protects. Several: none, the
// multi-GPU case the plan defers -- guessing which one GTG watches would put
// another GPU's apps on the record. None at all: the adapter Windows' own GPU
// readings come from, chosen by the same rule (wingpu::ChooseAdapter) over the
// same adapters, so Details and the alert names describe the GPU the records
// show. Before this, a machine without NVIDIA had no GPU or VRAM per app.
[[nodiscard]] constexpr AdapterSource ChooseAdapterSource(const int nvidia_adapters) noexcept {
    if (nvidia_adapters == 1) return AdapterSource::Nvidia;
    if (nvidia_adapters == 0) return AdapterSource::Windows;
    return AdapterSource::None;
}

// The adapter wingpu chose, described by the VRAM record's rule.
[[nodiscard]] inline GpuAdapter WindowsGpuAdapter(const std::int32_t luid_high,
                                                  const std::uint32_t luid_low,
                                                  const std::span<const wingpu::Segment> segments,
                                                  const wingpu::AdapterFacts& facts) {
    GpuAdapter adapter;
    adapter.source = GpuAdapter::Source::Windows;
    adapter.luid = PdhLuid(luid_high, luid_low);
    adapter.shared_memory = wingpu::SharesSystemMemory(segments, facts);
    adapter.integrated = facts.integrated;
    if (const auto memory = wingpu::AdapterMemory(segments, facts))
        adapter.memory_bytes = memory->total_bytes;
    return adapter;
}

}  // namespace gtg::topapp
