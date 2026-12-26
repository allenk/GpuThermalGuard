#pragma once
#include <windows.h>
#include <string>

#include "supervision/driver_events.hpp"
#include "supervision/safe_power.hpp"

namespace gtg::supervision {
// Internal roles only. No NVML code or DLL is used by RunSupervisor.
struct SupervisorOptions {
    const wchar_t* singleton_name{L"Local\\GpuThermalGuard.Supervisor.v1"};
    unsigned watchdog_ms{90000};
    bool journal{true};
    // Hears the driver's own reports of a reset, and alerts. Null listens to
    // nothing: a test must not read the machine's log or write its registry.
    DriverEvents* driver_events{};
};
int RunSupervisor(const std::wstring& executable, int show_command,
                  const SupervisorOptions& options = {});
bool AttachChild(const wchar_t* mapping_handle) noexcept;
bool IsChild() noexcept;
#ifdef GTG_FEATURE_UPDATE
// The supervisor's process id, as the supervisor wrote it into the mapping; 0
// outside a supervised Tray.
DWORD SupervisorPid() noexcept;
#endif
bool TakeRecoveryLatch() noexcept;
void MarkCleanExit() noexcept;
void ReportHealth(bool ready, bool valid_sample = true) noexcept;
// The heartbeat of a Tray on a machine with no NVIDIA GPU: monitoring only.
void ReportNoGpu() noexcept;
void RequestRecovery() noexcept;
// A GPU appeared while the Tray monitored only: replace it with a fresh Tray
// that protects it.
void RequestFreshStart() noexcept;
// A driver reset the supervisor heard of. The event is signalled when one is
// waiting (null outside a supervised Tray); taking it is for whoever owns the
// power limit, which then reports what became of safe power, on every tick
// while the reset holds it.
HANDLE DriverResetEvent() noexcept;
bool TakeDriverReset() noexcept;
void ReportSafePower(SafePower state, unsigned int watts) noexcept;
// Asks the supervisor to show the last driver event. False outside a supervised
// Tray, where nothing listens for them.
bool ShowLastDriverEvent() noexcept;
std::string TargetUuid();
bool PinTargetUuid(const std::string& uuid) noexcept;
// Shared by Service and local protection; acquired on the writer thread.
class WriterLease {
public:
    WriterLease() noexcept;
    ~WriterLease();
    WriterLease(const WriterLease&) = delete;
    WriterLease& operator=(const WriterLease&) = delete;
    bool acquired() const noexcept { return acquired_; }
private:
    HANDLE handle_{};
    bool acquired_{};
};
}  // namespace gtg::supervision
