#pragma once

// GPU readings from Windows itself, for a machine without an NVIDIA GPU.
//
// The D3DKMT functions are exported by GDI32, which GTG already links. They are
// resolved at run time, so the import table is unchanged and a Windows without
// one of them simply has no reading. DXCore, which says whether an adapter is
// integrated, is loaded the same way. Nothing here can change the GPU: every
// call is a query.

#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <dxcore_interface.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace gtg::wingpu {

// ---------------------------------------------------------------------------
// The rules, free of Win32 so they can be tested.

struct AdapterFacts {
    bool software{};
    bool render{};
    // The adapter's three memory sizes (KMTQAITYPE_GETSEGMENTSIZE): its own
    // video memory, system memory set aside for it, and the system memory it
    // may share.
    std::uint64_t dedicated_bytes{};
    std::uint64_t dedicated_system_bytes{};
    std::uint64_t shared_system_bytes{};
    // Whether Windows calls it an integrated GPU (DXCore's IsIntegrated);
    // nothing when Windows does not say.
    std::optional<bool> integrated;
};

// The adapter that stands in for NVML's card: a hardware adapter that renders,
// the one with the most dedicated memory, so a discrete card wins over the
// integrated GPU beside it. Never a software adapter: Basic Render, all a
// Hyper-V VM has, would report the CPU's work as a GPU's.
[[nodiscard]] inline std::optional<std::size_t> ChooseAdapter(
    const std::span<const AdapterFacts> adapters) noexcept {
    std::optional<std::size_t> best;
    for (std::size_t i = 0; i < adapters.size(); ++i) {
        const AdapterFacts& adapter = adapters[i];
        if (adapter.software || !adapter.render) continue;
        if (!best || adapter.dedicated_bytes > adapters[*best].dedicated_bytes) best = i;
    }
    return best;
}

// GPU % as Task Manager shows it: the busiest engine over the interval. Running
// time and the interval are both in 100 ns units. A counter that went backwards
// (an adapter reset) says nothing about the interval and is skipped.
[[nodiscard]] inline std::optional<double> BusiestNodePercent(
    const std::span<const std::uint64_t> before, const std::span<const std::uint64_t> after,
    const std::uint64_t elapsed_100ns) noexcept {
    if (elapsed_100ns == 0 || before.empty() || before.size() != after.size()) {
        return std::nullopt;
    }
    double busiest = 0.0;
    for (std::size_t i = 0; i < before.size(); ++i) {
        if (after[i] < before[i]) continue;
        const double percent =
            100.0 * static_cast<double>(after[i] - before[i]) / static_cast<double>(elapsed_100ns);
        busiest = std::max(busiest, percent);
    }
    return std::min(busiest, 100.0);
}

struct Segment {
    std::uint64_t commit_limit{};
    std::uint64_t bytes_committed{};
    std::uint64_t bytes_resident{};
    bool aperture{};
};

struct Memory {
    std::uint64_t used_bytes{};
    std::uint64_t total_bytes{};
};

// Whether the adapter has memory of its own: a segment that is not an aperture
// into system memory. Discrete cards have one, and so does an integrated GPU
// with a carve-out; most integrated GPUs have none.
[[nodiscard]] inline bool HasLocalMemory(const std::span<const Segment> segments) noexcept {
    return std::any_of(segments.begin(), segments.end(),
                       [](const Segment& segment) { return !segment.aperture; });
}

// Dedicated memory: what is resident in the segments that are not apertures
// into system memory, against the adapter's dedicated size (the sum of those
// segments when the adapter does not say). Nothing for an adapter without such
// a segment; SharedMemory reads that one.
[[nodiscard]] inline std::optional<Memory> DedicatedMemory(const std::span<const Segment> segments,
                                                           const std::uint64_t dedicated_size) {
    Memory memory;
    std::uint64_t limits = 0;
    bool any = false;
    for (const Segment& segment : segments) {
        if (segment.aperture) continue;
        any = true;
        memory.used_bytes += segment.bytes_resident;
        limits += segment.commit_limit;
    }
    memory.total_bytes = dedicated_size != 0 ? dedicated_size : limits;
    if (!any || memory.total_bytes == 0) return std::nullopt;
    return memory;
}

// Task Manager's GPU memory for an adapter sharing system memory: what is
// resident in every segment, against the memory sizes the adapter states.
// The apertures' own limits are not that total (on the owner's machine they
// read 190.92 GiB, 187.39 GiB and 16 EiB); the adapter's sizes are. Nothing
// when the adapter states no size: a total made up here would turn the 70 %
// alert into a guess.
[[nodiscard]] inline std::optional<Memory> SharedMemory(const std::span<const Segment> segments,
                                                        const std::uint64_t total_size) {
    if (segments.empty() || total_size == 0) return std::nullopt;
    Memory memory;
    for (const Segment& segment : segments)
        memory.used_bytes += segment.bytes_resident;
    memory.total_bytes = total_size;
    return memory;
}

// Whether the adapter's memory is the machine's own: Windows calls it
// integrated, or it has no segment of its own. A local segment alone does not
// say so. The owner's Intel notebook reports a 128 MiB segment reserved by the
// firmware and allocates nothing from it, while 1.6 GB sit in the apertures,
// and an AMD carve-out is the same DDR as the shared pool, set aside at boot.
// Windows' answer only widens the rule: an adapter with no segment of its own
// shares system memory whatever Windows says, and when Windows does not answer
// the segments decide alone.
[[nodiscard]] inline bool SharesSystemMemory(const std::span<const Segment> segments,
                                             const AdapterFacts& facts) noexcept {
    if (segments.empty()) return false;
    return facts.integrated.value_or(false) || !HasLocalMemory(segments);
}

// The VRAM reading. A card with memory of its own reads that, as before; an
// adapter sharing system memory reads Task Manager's GPU memory: every
// segment's resident bytes against all of its memory -- its own, if any, and
// the system pools -- so what is counted as used is always inside the total.
// On the owner's Intel notebook that is 1.65 of 18.05 GiB, where the local
// segment alone read 0 of 0.12 (「至少能跟工作管理員那樣」). The machine's RAM
// record counts the same bytes: that is what an integrated GPU's memory is.
[[nodiscard]] inline std::optional<Memory> AdapterMemory(const std::span<const Segment> segments,
                                                         const AdapterFacts& facts) {
    if (!SharesSystemMemory(segments, facts)) {
        return DedicatedMemory(segments, facts.dedicated_bytes);
    }
    return SharedMemory(
        segments, facts.dedicated_bytes + facts.dedicated_system_bytes + facts.shared_system_bytes);
}

// The adapter's main temperature sensor, in tenths of a degree. Zero is how a
// driver without the sensor answers, and a value no GPU survives is not a
// reading.
[[nodiscard]] inline std::optional<double> TemperatureC(const std::uint32_t tenths) noexcept {
    if (tenths == 0 || tenths > 1'500) return std::nullopt;
    return static_cast<double>(tenths) / 10.0;
}

// ---------------------------------------------------------------------------
// The queries.

struct Api {
    PFND3DKMT_ENUMADAPTERS2 enum_adapters{};
    PFND3DKMT_QUERYADAPTERINFO query_adapter_info{};
    PFND3DKMT_QUERYSTATISTICS query_statistics{};
    PFND3DKMT_CLOSEADAPTER close_adapter{};

    [[nodiscard]] bool complete() const noexcept {
        return enum_adapters != nullptr && query_adapter_info != nullptr &&
               query_statistics != nullptr && close_adapter != nullptr;
    }
};

// GDI32 is loaded from System32 and never unloaded: GTG imports it anyway, and
// the probe keeps it for the life of the process.
[[nodiscard]] inline Api ResolveApi() noexcept {
    Api api;
    const HMODULE gdi = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (gdi == nullptr) return api;
    api.enum_adapters =
        reinterpret_cast<PFND3DKMT_ENUMADAPTERS2>(GetProcAddress(gdi, "D3DKMTEnumAdapters2"));
    api.query_adapter_info =
        reinterpret_cast<PFND3DKMT_QUERYADAPTERINFO>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo"));
    api.query_statistics =
        reinterpret_cast<PFND3DKMT_QUERYSTATISTICS>(GetProcAddress(gdi, "D3DKMTQueryStatistics"));
    api.close_adapter =
        reinterpret_cast<PFND3DKMT_CLOSEADAPTER>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
    return api;
}

template <class Value>
[[nodiscard]] bool QueryInfo(const Api& api, const D3DKMT_HANDLE adapter,
                             const KMTQUERYADAPTERINFOTYPE type, Value& out) noexcept {
    D3DKMT_QUERYADAPTERINFO query{};
    query.hAdapter = adapter;
    query.Type = type;
    query.pPrivateDriverData = &out;
    query.PrivateDriverDataSize = static_cast<UINT>(sizeof(Value));
    return api.query_adapter_info(&query) >= 0;
}

struct Adapter {
    D3DKMT_HANDLE handle{};
    LUID luid{};
    AdapterFacts facts;
    std::wstring name;
};

// Whether Windows calls each adapter integrated: DXCore's IsIntegrated, asked
// by LUID (Windows 10 build 18936 and later). dxcore.dll is loaded from
// System32 the first time and kept, as GDI32 is; the factory and each adapter
// object are released here. An adapter Windows says nothing about keeps no
// answer, and the memory rule then goes by its segments. About 3 ms, once per
// OpenAdapters.
inline void QueryIntegrated(std::vector<Adapter>& adapters) noexcept {
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    static const CreateFactory create = []() noexcept -> CreateFactory {
        const HMODULE dxcore = LoadLibraryExW(L"dxcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dxcore == nullptr) return nullptr;
        return reinterpret_cast<CreateFactory>(
            GetProcAddress(dxcore, "DXCoreCreateAdapterFactory"));
    }();
    if (create == nullptr || adapters.empty()) return;
    IDXCoreAdapterFactory* factory = nullptr;
    if (FAILED(create(__uuidof(IDXCoreAdapterFactory), reinterpret_cast<void**>(&factory))) ||
        factory == nullptr) {
        return;
    }
    for (Adapter& adapter : adapters) {
        IDXCoreAdapter* core = nullptr;
        if (FAILED(factory->GetAdapterByLuid(adapter.luid, __uuidof(IDXCoreAdapter),
                                             reinterpret_cast<void**>(&core))) ||
            core == nullptr) {
            continue;
        }
        bool integrated = false;
        if (core->IsPropertySupported(DXCoreAdapterProperty::IsIntegrated) &&
            SUCCEEDED(core->GetProperty(DXCoreAdapterProperty::IsIntegrated, sizeof(integrated),
                                        &integrated))) {
            adapter.facts.integrated = integrated;
        }
        core->Release();
    }
    factory->Release();
}

// Every adapter Windows knows, opened. Each handle is the caller's to close
// with CloseAdapters.
[[nodiscard]] inline std::vector<Adapter> OpenAdapters(const Api& api) {
    std::vector<Adapter> adapters;
    if (!api.complete()) return adapters;
    D3DKMT_ENUMADAPTERS2 count{};
    if (api.enum_adapters(&count) < 0 || count.NumAdapters == 0) return adapters;
    std::vector<D3DKMT_ADAPTERINFO> infos(count.NumAdapters);
    D3DKMT_ENUMADAPTERS2 list{};
    list.NumAdapters = count.NumAdapters;
    list.pAdapters = infos.data();
    if (api.enum_adapters(&list) < 0) return adapters;
    infos.resize(list.NumAdapters);
    for (const D3DKMT_ADAPTERINFO& info : infos) {
        Adapter adapter;
        adapter.handle = info.hAdapter;
        adapter.luid = info.AdapterLuid;
        D3DKMT_ADAPTERTYPE type{};
        if (QueryInfo(api, info.hAdapter, KMTQAITYPE_ADAPTERTYPE, type)) {
            adapter.facts.software = type.SoftwareDevice != 0;
            adapter.facts.render = type.RenderSupported != 0;
        }
        D3DKMT_SEGMENTSIZEINFO sizes{};
        if (QueryInfo(api, info.hAdapter, KMTQAITYPE_GETSEGMENTSIZE, sizes)) {
            adapter.facts.dedicated_bytes = sizes.DedicatedVideoMemorySize;
            adapter.facts.dedicated_system_bytes = sizes.DedicatedSystemMemorySize;
            adapter.facts.shared_system_bytes = sizes.SharedSystemMemorySize;
        }
        D3DKMT_ADAPTERREGISTRYINFO registry{};
        if (QueryInfo(api, info.hAdapter, KMTQAITYPE_ADAPTERREGISTRYINFO, registry)) {
            registry.AdapterString[MAX_PATH - 1] = L'\0';
            adapter.name = registry.AdapterString;
        }
        adapters.push_back(std::move(adapter));
    }
    QueryIntegrated(adapters);
    return adapters;
}

inline void CloseAdapters(const Api& api, std::vector<Adapter>& adapters) noexcept {
    for (const Adapter& adapter : adapters) {
        D3DKMT_CLOSEADAPTER close{};
        close.hAdapter = adapter.handle;
        (void)api.close_adapter(&close);
    }
    adapters.clear();
}

struct Shape {
    std::uint32_t nodes{};
    std::uint32_t segments{};
};

[[nodiscard]] inline std::optional<Shape> QueryShape(const Api& api, const LUID luid) noexcept {
    D3DKMT_QUERYSTATISTICS query{};
    query.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
    query.AdapterLuid = luid;
    if (api.query_statistics(&query) < 0) return std::nullopt;
    return Shape{query.QueryResult.AdapterInformation.NodeCount,
                 query.QueryResult.AdapterInformation.NbSegments};
}

// Each node's running time, in 100 ns units. Empty when any query fails, so a
// partial set is never compared with a whole one.
[[nodiscard]] inline std::vector<std::uint64_t> QueryNodeTimes(const Api& api, const LUID luid,
                                                               const std::uint32_t nodes) {
    std::vector<std::uint64_t> times;
    times.reserve(nodes);
    for (std::uint32_t node = 0; node < nodes; ++node) {
        D3DKMT_QUERYSTATISTICS query{};
        query.Type = D3DKMT_QUERYSTATISTICS_NODE;
        query.AdapterLuid = luid;
        query.QueryNode.NodeId = node;
        if (api.query_statistics(&query) < 0) return {};
        const LONGLONG running =
            query.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart;
        times.push_back(running > 0 ? static_cast<std::uint64_t>(running) : 0);
    }
    return times;
}

[[nodiscard]] inline std::vector<Segment> QuerySegments(const Api& api, const LUID luid,
                                                        const std::uint32_t segments) {
    std::vector<Segment> result;
    result.reserve(segments);
    for (std::uint32_t id = 0; id < segments; ++id) {
        D3DKMT_QUERYSTATISTICS query{};
        query.Type = D3DKMT_QUERYSTATISTICS_SEGMENT;
        query.AdapterLuid = luid;
        query.QuerySegment.SegmentId = id;
        if (api.query_statistics(&query) < 0) return {};
        const auto& info = query.QueryResult.SegmentInformation;
        result.push_back(
            {info.CommitLimit, info.BytesCommitted, info.BytesResident, info.Aperture != 0});
    }
    return result;
}

// The adapter's own counters for its first physical adapter. Drivers before
// WDDM 2.5, and some after, do not answer.
[[nodiscard]] inline std::optional<D3DKMT_ADAPTER_PERFDATA> QueryPerfData(
    const Api& api, const D3DKMT_HANDLE adapter) noexcept {
    D3DKMT_ADAPTER_PERFDATA perf{};
    perf.PhysicalAdapterIndex = 0;
    if (!QueryInfo(api, adapter, KMTQAITYPE_ADAPTERPERFDATA, perf)) return std::nullopt;
    return perf;
}

[[nodiscard]] inline std::uint64_t Now100ns() noexcept {
    LARGE_INTEGER frequency{};
    LARGE_INTEGER counter{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    if (frequency.QuadPart <= 0) return 0;
    const auto ticks = static_cast<std::uint64_t>(counter.QuadPart);
    const auto per_second = static_cast<std::uint64_t>(frequency.QuadPart);
    return ticks / per_second * 10'000'000ULL + ticks % per_second * 10'000'000ULL / per_second;
}

}  // namespace gtg::wingpu
