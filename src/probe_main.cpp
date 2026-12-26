#include "nvml/nvml_loader.hpp"
#include "wingpu/d3dkmt.hpp"

#include <windows.h>

#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

void PrintPower(const std::string_view label, const std::optional<unsigned int> milliwatts) {
    std::cout << "  " << std::left << std::setw(26) << label;
    if (milliwatts.has_value()) {
        std::cout << std::fixed << std::setprecision(1)
                  << static_cast<double>(*milliwatts) / 1000.0 << " W\n";
    } else {
        std::cout << "not supported\n";
    }
}

void PrintMemory(const std::string_view label, const std::optional<std::uint64_t> bytes) {
    std::cout << "  " << std::left << std::setw(26) << label;
    if (bytes.has_value()) {
        constexpr double kBytesPerGiB = 1024.0 * 1024.0 * 1024.0;
        std::cout << std::fixed << std::setprecision(2)
                  << static_cast<double>(*bytes) / kBytesPerGiB << " GiB\n";
    } else {
        std::cout << "not supported\n";
    }
}

template <typename Value>
void PrintOptional(const std::string_view label, const std::optional<Value>& value, const char* unit) {
    std::cout << "  " << std::left << std::setw(26) << label;
    if (value.has_value()) {
        std::cout << *value << ' ' << unit << '\n';
    } else {
        std::cout << "not supported\n";
    }
}

std::string Narrow(const std::wstring& text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(),
                        size, nullptr, nullptr);
    return result;
}

double GiB(const std::uint64_t bytes) {
    return static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
}

// Windows' own readings beside NVML's, once a second: what a machine without
// an NVIDIA GPU would be shown, checked against the card's real numbers. Every
// call is a query; NVML is optional, so the same build runs on any GPU.
int RunWindowsGpu(const int seconds, const std::optional<std::size_t> forced) {
    namespace wg = gtg::wingpu;
    std::cout << "GPU Thermal Guard - read-only Windows GPU readings (D3DKMT)\n";
    std::cout << "Queries only. No GPU settings will be changed.\n\n";
    const wg::Api api = wg::ResolveApi();
    if (!api.complete()) {
        std::cerr << "The D3DKMT functions are not exported by this Windows' gdi32.dll.\n";
        return 3;
    }
    std::vector<wg::Adapter> adapters = wg::OpenAdapters(api);
    struct Close {
        const wg::Api& api;
        std::vector<wg::Adapter>& adapters;
        ~Close() { wg::CloseAdapters(api, adapters); }
    } close{api, adapters};

    std::vector<wg::AdapterFacts> facts;
    std::cout << std::fixed;
    for (std::size_t i = 0; i < adapters.size(); ++i) {
        const wg::Adapter& adapter = adapters[i];
        facts.push_back(adapter.facts);
        std::cout << "Adapter " << i << ": " << Narrow(adapter.name) << "\n";
        std::cout << "  LUID " << std::hex << adapter.luid.HighPart << ":" << adapter.luid.LowPart
                  << std::dec << (adapter.facts.software ? "  software" : "  hardware")
                  << (adapter.facts.render ? ", renders" : ", display only") << "\n";
        // The three sizes Task Manager's memory totals come from.
        std::cout << "  sizes: dedicated video " << std::setprecision(2)
                  << GiB(adapter.facts.dedicated_bytes) << " GiB, dedicated system "
                  << GiB(adapter.facts.dedicated_system_bytes) << " GiB, shared system "
                  << GiB(adapter.facts.shared_system_bytes) << " GiB\n";
        // DXCore's answer, which decides how an adapter with its own segment
        // is read.
        std::cout << "  integrated (Windows): "
                  << (!adapter.facts.integrated   ? "unknown"
                      : *adapter.facts.integrated ? "yes"
                                                  : "no")
                  << "\n";
        const auto shape = wg::QueryShape(api, adapter.luid);
        if (!shape) {
            std::cout << "  statistics: not answered\n";
            continue;
        }
        std::cout << "  nodes " << shape->nodes << ", segments " << shape->segments << "\n";
        const auto segments = wg::QuerySegments(api, adapter.luid, shape->segments);
        for (std::uint32_t id = 0; const wg::Segment& segment : segments) {
            std::cout << "    segment " << id++ << (segment.aperture ? " aperture " : " local    ")
                      << "limit " << std::setprecision(2) << GiB(segment.commit_limit)
                      << " GiB, committed " << GiB(segment.bytes_committed) << " GiB, resident "
                      << GiB(segment.bytes_resident) << " GiB\n";
        }
        // The VRAM record GTG would show for it, and by which rule.
        std::cout << "  vram record: ";
        if (const auto memory = wg::AdapterMemory(segments, adapter.facts)) {
            std::cout << GiB(memory->used_bytes) << "/" << GiB(memory->total_bytes) << " GiB ("
                      << (!wg::SharesSystemMemory(segments, adapter.facts)
                              ? "local segments against dedicated video"
                              : "every segment against dedicated video + system memory")
                      << ")\n";
        } else {
            std::cout << "none\n";
        }
        if (const auto perf = wg::QueryPerfData(api, adapter.handle)) {
            std::cout << "  perfdata: temperature " << perf->Temperature << " (0.1 C), power "
                      << perf->Power << " (0.1 %), fan " << perf->FanRPM << " rpm, memory "
                      << perf->MemoryFrequency / 1'000'000ULL << " MHz\n";
        } else {
            std::cout << "  perfdata: not answered\n";
        }
    }
    const auto chosen = wg::ChooseAdapter(facts);
    if (!chosen) {
        std::cout << "\nNo hardware adapter to read: nothing would be shown.\n";
        if (!forced) return 0;
    } else {
        std::cout << "\nChosen: adapter " << *chosen << " (" << Narrow(adapters[*chosen].name)
                  << ")\n";
    }
    // An adapter named on the command line, to read one GTG would not choose
    // (the integrated GPU beside a discrete card).
    const std::size_t read = forced ? *forced : *chosen;
    if (read >= adapters.size()) {
        std::cerr << "No adapter " << read << ".\n";
        return 5;
    }
    const wg::Adapter& adapter = adapters[read];
    if (forced) std::cout << "Reading: adapter " << read << " (" << Narrow(adapter.name) << ")\n";

    gtg::nvml::Library nvml;
    const bool have_nvml = nvml.Initialize();
    std::cout << (have_nvml ? "NVML: device 0 beside it\n" : "NVML: not available\n") << "\n";

    const auto shape = wg::QueryShape(api, adapter.luid);
    if (!shape) return 4;
    std::vector<std::uint64_t> before = wg::QueryNodeTimes(api, adapter.luid, shape->nodes);
    std::uint64_t before_time = wg::Now100ns();
    for (int second = 1; second <= seconds; ++second) {
        Sleep(1'000);
        // What one reading costs, as the Tray would pay it once a second.
        const std::uint64_t cost_start = wg::Now100ns();
        const std::vector<std::uint64_t> after =
            wg::QueryNodeTimes(api, adapter.luid, shape->nodes);
        const std::uint64_t after_time = wg::Now100ns();
        const auto percent = wg::BusiestNodePercent(before, after, after_time - before_time);
        before = after;
        before_time = after_time;
        const std::uint64_t nodes_done = wg::Now100ns();
        const auto segments = wg::QuerySegments(api, adapter.luid, shape->segments);
        const std::uint64_t segments_done = wg::Now100ns();
        const auto memory = wg::AdapterMemory(segments, adapter.facts);
        // Over the same segments the rule reads.
        const bool shared = wg::SharesSystemMemory(segments, adapter.facts);
        std::uint64_t committed = 0;
        for (const wg::Segment& segment : segments) {
            if (shared || !segment.aperture) committed += segment.bytes_committed;
        }
        const auto perf = wg::QueryPerfData(api, adapter.handle);
        const auto temperature = perf ? wg::TemperatureC(perf->Temperature) : std::nullopt;
        const std::uint64_t perf_done = wg::Now100ns();
        const auto micros = [](const std::uint64_t from, const std::uint64_t to) {
            return static_cast<double>(to - from) / 10.0;
        };

        std::cout << std::setw(3) << second << "s  read " << std::setprecision(0)
                  << std::setw(4) << micros(cost_start, perf_done) << " us (nodes "
                  << micros(cost_start, nodes_done) << ", segments "
                  << micros(nodes_done, segments_done) << ", perf "
                  << micros(segments_done, perf_done) << ")  windows: gpu ";
        if (percent) {
            std::cout << std::setprecision(1) << std::setw(5) << *percent << "%";
        } else {
            std::cout << "    -";
        }
        std::cout << "  vram ";
        if (memory) {
            std::cout << std::setprecision(2) << GiB(memory->used_bytes) << "/"
                      << GiB(memory->total_bytes) << " GiB (committed " << GiB(committed) << ")";
        } else {
            std::cout << "-";
        }
        std::cout << "  temp ";
        if (temperature) {
            std::cout << std::setprecision(1) << *temperature << " C";
        } else {
            std::cout << "-";
        }
        if (perf) std::cout << "  power " << std::setprecision(1) << perf->Power / 10.0 << "%";
        if (have_nvml) {
            const auto devices = nvml.ProbeDevices();
            if (!devices.empty()) {
                const auto& device = devices.front();
                std::cout << "  | nvml: gpu ";
                if (device.gpu_utilization_percent) {
                    std::cout << *device.gpu_utilization_percent << "%";
                }
                if (device.memory_used_bytes) {
                    std::cout << "  vram " << std::setprecision(2) << GiB(*device.memory_used_bytes)
                              << " GiB";
                }
                if (device.temperature_c) std::cout << "  temp " << *device.temperature_c << " C";
                if (device.power_usage_mw) {
                    std::cout << "  power " << std::setprecision(1)
                              << *device.power_usage_mw / 1000.0 << " W";
                }
            }
        }
        std::cout << std::endl;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    ::SetConsoleOutputCP(CP_UTF8);
    // --windows-gpu [seconds] [adapter]
    if (argc >= 2 && std::string_view(argv[1]) == "--windows-gpu") {
        const int seconds = argc >= 3 ? std::max(1, std::atoi(argv[2])) : 10;
        std::optional<std::size_t> forced;
        if (argc >= 4) forced = static_cast<std::size_t>(std::max(0, std::atoi(argv[3])));
        return RunWindowsGpu(seconds, forced);
    }
    std::cout << "GPU Thermal Guard - read-only NVML capability probe\n";
    std::cout << "No GPU settings will be changed.\n\n";

    gtg::nvml::Library nvml;
    if (!nvml.Initialize()) {
        std::cerr << "NVML initialization failed: " << nvml.last_error() << '\n';
        return 1;
    }

    std::cout << "Driver: " << nvml.driver_version() << "\n";
    const auto devices = nvml.ProbeDevices();
    if (devices.empty()) {
        std::cerr << "No accessible NVIDIA GPU found.";
        if (!nvml.last_error().empty()) {
            std::cerr << " " << nvml.last_error();
        }
        std::cerr << '\n';
        return 2;
    }

    for (const auto& device : devices) {
        std::cout << "\nGPU " << device.index << ": " << device.name << "\n";
        std::cout << "  " << std::left << std::setw(26) << "UUID" << device.uuid << '\n';
        std::cout << "  " << std::left << std::setw(26) << "VBIOS" << device.vbios_version << '\n';
        PrintOptional("Temperature", device.temperature_c, "C");
        PrintPower("Power usage", device.power_usage_mw);
        PrintMemory("VRAM used", device.memory_used_bytes);
        PrintMemory("VRAM total", device.memory_total_bytes);
        PrintMemory("VRAM reserved", device.memory_reserved_bytes);
        PrintPower("Configured power limit", device.configured_power_limit_mw);
        PrintPower("Enforced power limit", device.enforced_power_limit_mw);
        PrintPower("Default power limit", device.default_power_limit_mw);
        PrintPower("Minimum power limit", device.minimum_power_limit_mw);
        PrintPower("Maximum power limit", device.maximum_power_limit_mw);
        PrintOptional("GPU max T.Limit", device.gpu_max_tlimit_c, "C");
        PrintOptional("Slowdown T.Limit", device.slowdown_tlimit_c, "C");
        PrintOptional("Shutdown T.Limit", device.shutdown_tlimit_c, "C");
        PrintOptional("Thermal margin", device.thermal_margin_c, "C");
    }

    return 0;
}
