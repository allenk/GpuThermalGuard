#pragma once

#include <windows.h>
#include <psapi.h>

#include <cstdint>
#include <optional>

namespace gtg::topapp {

// PROCESS_MEMORY_COUNTERS_EX2 is declared only for NTDDI_WIN10_CU and later;
// this build targets plain Windows 10. Same layout, documented.
struct MemoryCountersEx2 {
    PROCESS_MEMORY_COUNTERS_EX base;
    SIZE_T private_working_set;
    ULONG64 shared_commit;
};

// What the private working set holds before the call. No process has that
// many bytes, so a value still equal to it was not written.
inline constexpr SIZE_T kUnwrittenPrivateWorkingSet = ~SIZE_T{0};

// The structure to hand K32GetProcessMemoryInfo.
[[nodiscard]] inline MemoryCountersEx2 MemoryCountersRequest() noexcept {
    MemoryCountersEx2 counters{};
    counters.base.cb = sizeof(counters);
    counters.private_working_set = kUnwrittenPrivateWorkingSet;
    return counters;
}

// A process's private bytes from a call that succeeded: its private working
// set where this Windows reported one, else its commit charge.
//
// A Windows older than the larger structure need not refuse it: handed a size
// larger than it knows, Windows succeeds, fills what it knows, reports that in
// `cb` and leaves the rest as it was. Read without these checks, every process
// on such a Windows holds nothing, and a RAM alert never names one.
[[nodiscard]] inline std::optional<std::uint64_t> PrivateBytes(
    const MemoryCountersEx2& counters) noexcept {
    if (counters.base.cb >= sizeof(MemoryCountersEx2) &&
        counters.private_working_set != kUnwrittenPrivateWorkingSet) {
        return counters.private_working_set;
    }
    if (counters.base.cb >= sizeof(PROCESS_MEMORY_COUNTERS_EX)) return counters.base.PrivateUsage;
    return std::nullopt;
}

// The part of a process's working set that is not its private memory: the
// images it runs and the files it maps. A model a server maps rather than
// reads sits here whole -- 107 GB against a private working set of 0.15 GB,
// measured 2026-12-16. Where the commit charge stands in for the private
// working set, the part comes out smaller, never larger.
[[nodiscard]] inline std::uint64_t ShareableBytes(const MemoryCountersEx2& counters) noexcept {
    const auto own = PrivateBytes(counters);
    if (!own) return 0;
    const std::uint64_t working = counters.base.WorkingSetSize;
    return working > *own ? working - *own : 0;
}

// An app's memory: every process's private memory, and the shareable part of
// the one process holding the most. An app's processes map mostly the same
// images, so adding their shareable parts would count one DLL once for each
// process; a file only one of them maps is still counted whole.
class AppMemory {
public:
    void Add(const std::uint64_t private_bytes, const std::uint64_t shareable_bytes) noexcept {
        private_ += private_bytes;
        if (shareable_bytes > shareable_) shareable_ = shareable_bytes;
    }

    [[nodiscard]] std::uint64_t Bytes() const noexcept { return private_ + shareable_; }

private:
    std::uint64_t private_{};
    std::uint64_t shareable_{};
};

}  // namespace gtg::topapp
