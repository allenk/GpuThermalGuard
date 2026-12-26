#include "supervision/supervisor.hpp"
#include "supervision/recovery_policy.hpp"
#include "logging/logger.hpp"
#ifdef GTG_FEATURE_UPDATE
#include "update/files.hpp"
#endif

#include <sddl.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <format>
#include <vector>

namespace gtg::supervision {
namespace {
constexpr DWORD kSignature = 0x47544733;
constexpr DWORD kRecoveryExit = 0xE0470001;
constexpr DWORD kHangExit = 0xE0470002;
constexpr DWORD kFreshStartExit = 0xE0470003;
struct Shared {
    DWORD signature;
    DWORD child_pid;
    LONG recovery;
    volatile LONG clean_exit;
    volatile LONG restart_requested;
    volatile LONG ready;
    volatile LONG identity_ready;
    volatile LONG no_gpu;
    volatile LONG fresh_start;
    volatile LONG driver_reset;
    volatile LONG safe_power;
    volatile LONG safe_power_w;
    volatile LONG show_last_event;
    // The inherited event's value in the child; the same for every child.
    std::uint64_t driver_reset_event;
    alignas(8) volatile LONG64 heartbeat;
    alignas(8) volatile LONG64 first_sample;
    char uuid[96];
#ifdef GTG_FEATURE_UPDATE
    // So the Tray can start an update script with the supervisor as its parent.
    DWORD supervisor_pid;
#endif
};
Shared* shared_{};  // Attached before starting threads; mapping lives until exit.
HANDLE driver_reset_event_{};  // The child's own; open until exit.

std::uint64_t AwakeMs() noexcept {
    ULONGLONG ticks{};
    if (QueryUnbiasedInterruptTime(&ticks)) return ticks / 10000;
    return GetTickCount64();
}
struct Handle {
    HANDLE value{};
    explicit Handle(HANDLE h = nullptr) : value(h) {}
    ~Handle() { if (value) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
struct View {
    Shared* value{};
    ~View() { if (value) UnmapViewOfFile(value); }
};
void ActivateExisting() noexcept {
    DWORD_PTR ignored{};
    (void)SendMessageTimeoutW(HWND_BROADCAST,
        RegisterWindowMessageW(L"GpuThermalGuard.Activate.v1"), 0, 0,
        SMTO_ABORTIFHUNG | SMTO_NORMAL, 1000, &ignored);
}
#ifdef GTG_FEATURE_UPDATE
// While an update script waits on this build, the first ready is its health
// signal: protection is ready as this supervisor judges it. Written beside the
// plan and renamed into place, naming this process, which the script started.
// A child with no GPU to protect counts only when the build that handed off
// had none either: one that cannot find the GPU its predecessor protected is
// not a good build, and the script puts the old one back.
void ReportReadyForUpdate(const std::wstring& executable, const bool no_gpu) noexcept {
    const std::wstring::size_type slash = executable.find_last_of(L'\\');
    if (slash == std::wstring::npos) return;
    const std::wstring work = executable.substr(0, slash + 1) + update::kWorkFolderName + L"\\";
    const std::wstring plan = work + update::kPlanFileName;
    if (GetFileAttributesW(plan.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    if (no_gpu && GetFileAttributesW((work + update::kUnprotectedFileName).c_str()) ==
                      INVALID_FILE_ATTRIBUTES) {
        logging::Warning(
            L"SUPERVISOR not reporting ready: no GPU here, and the build that "
            L"handed off protected one");
        return;
    }
    const std::wstring ready = work + update::kReadyFileName;
    const std::wstring temporary = ready + L".tmp";
    const std::string text = std::format("{{\"pid\":{}}}", GetCurrentProcessId());
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written{};
    const bool ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written,
        nullptr) && written == text.size();
    CloseHandle(file);
    if (!ok || !MoveFileExW(temporary.c_str(), ready.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        logging::Warning(std::format(L"SUPERVISOR could not report ready for the update (Win32 {})",
            GetLastError()));
        return;
    }
    logging::Info(L"SUPERVISOR reported ready to the update script");
}
#endif
}

bool AttachChild(const wchar_t* text) noexcept {
    if (!text || !*text) return false;
    wchar_t* end{};
    errno = 0;
    const auto raw = wcstoull(text, &end, 10);
    if (errno || !end || *end || !raw) return false;
    Handle mapping(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(raw)));
    auto* view = static_cast<Shared*>(MapViewOfFile(mapping.value,
        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Shared)));
    if (!view) return false;
    if (view->signature != kSignature || view->child_pid != GetCurrentProcessId()) {
        UnmapViewOfFile(view);
        return false;
    }
    shared_ = view;
    driver_reset_event_ =
        reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(view->driver_reset_event));
    // No inheritable supervision handles reach any future subprocess.
    if (driver_reset_event_ && !SetHandleInformation(driver_reset_event_, HANDLE_FLAG_INHERIT, 0)) {
        driver_reset_event_ = nullptr;  // the flag is still read on every tick
    }
    return true;
}
bool IsChild() noexcept { return shared_ != nullptr; }
#ifdef GTG_FEATURE_UPDATE
DWORD SupervisorPid() noexcept { return shared_ ? shared_->supervisor_pid : 0; }
#endif
bool TakeRecoveryLatch() noexcept { return shared_ && InterlockedExchange(&shared_->recovery, 0) != 0; }
void MarkCleanExit() noexcept {
    if (shared_) InterlockedExchange(&shared_->clean_exit, 1);
}
void ReportHealth(bool ready, bool valid_sample) noexcept {
    if (!shared_) return;
    InterlockedExchange(&shared_->ready, ready ? 1 : 0);
    InterlockedExchange64(&shared_->heartbeat, static_cast<LONG64>(AwakeMs()));
    if (valid_sample) InterlockedCompareExchange64(&shared_->first_sample, static_cast<LONG64>(AwakeMs()), 0);
}

void ReportNoGpu() noexcept {
    if (!shared_) return;
    InterlockedExchange(&shared_->ready, 0);
    InterlockedExchange(&shared_->no_gpu, 1);
    InterlockedExchange64(&shared_->heartbeat, static_cast<LONG64>(AwakeMs()));
}

void RequestRecovery() noexcept {
    if (!shared_) return;
    InterlockedExchange(&shared_->ready, 0);
    InterlockedExchange(&shared_->restart_requested, 1);
}

void RequestFreshStart() noexcept {
    if (shared_) InterlockedExchange(&shared_->fresh_start, 1);
}

HANDLE DriverResetEvent() noexcept {
    return driver_reset_event_;
}

bool TakeDriverReset() noexcept {
    return shared_ && InterlockedExchange(&shared_->driver_reset, 0) != 0;
}

void ReportSafePower(const SafePower state, const unsigned int watts) noexcept {
    if (!shared_) return;
    InterlockedExchange(&shared_->safe_power_w, static_cast<LONG>(watts));
    InterlockedExchange(&shared_->safe_power, static_cast<LONG>(state));
}

bool ShowLastDriverEvent() noexcept {
    if (!shared_) return false;
    InterlockedExchange(&shared_->show_last_event, 1);
    return true;
}

std::string TargetUuid() {
    return shared_ && InterlockedCompareExchange(&shared_->identity_ready, 0, 0)
        ? std::string(shared_->uuid, strnlen_s(shared_->uuid, sizeof(shared_->uuid)))
                   : std::string{};
}
bool PinTargetUuid(const std::string& uuid) noexcept {
    if (uuid.empty() || uuid.size() >= sizeof(Shared::uuid)) return false;
    if (!shared_) return true;
    // Sole protection-owner writer publishes once; UI reads only after the barrier.
    if (InterlockedCompareExchange(&shared_->identity_ready, 0, 0)) return uuid == shared_->uuid;
    memcpy(shared_->uuid, uuid.c_str(), uuid.size() + 1);
    InterlockedExchange(&shared_->identity_ready, 1);
    return true;
}

WriterLease::WriterLease() noexcept {
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &descriptor, nullptr)) return;
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
    handle_ = CreateMutexW(&attributes, FALSE, L"Global\\GpuThermalGuard.Writer.v2");
    LocalFree(descriptor);
    if (handle_) {
        const DWORD wait = WaitForSingleObject(handle_, 0);
        acquired_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
    }
}
WriterLease::~WriterLease() {
    if (acquired_) ReleaseMutex(handle_);
    if (handle_) CloseHandle(handle_);
}

int RunSupervisor(const std::wstring& executable, int show_command, const SupervisorOptions& options) {
    Handle singleton(CreateMutexW(nullptr, FALSE, options.singleton_name));
    if (!singleton.value) return static_cast<int>(GetLastError());
    if (GetLastError() == ERROR_ALREADY_EXISTS) { ActivateExisting(); return 0; }
    if (options.journal) (void)logging::Initialize(logging::Role::Supervisor);
    struct LogLifetime { ~LogLifetime() { logging::Shutdown(); } } log_lifetime;
    logging::Info(L"SUPERVISOR started; NVML-free; tray child isolation enabled");
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit,
        PAGE_READWRITE, 0, sizeof(Shared), nullptr));
    if (!mapping.value) return static_cast<int>(GetLastError());
    Handle reset_event(CreateEventW(&inherit, FALSE, FALSE, nullptr));
    if (!reset_event.value) return static_cast<int>(GetLastError());
    View view{static_cast<Shared*>(MapViewOfFile(mapping.value,
        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Shared)))};
    if (!view.value) return static_cast<int>(GetLastError());
    Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.value || !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation,
            &limits, sizeof(limits))) return static_cast<int>(GetLastError());
    SIZE_T bytes{};
    (void)InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<unsigned char> storage(bytes);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &bytes))
        return static_cast<int>(GetLastError());
    struct AttributesLifetime {
        LPPROC_THREAD_ATTRIBUTE_LIST value;
        ~AttributesLifetime() { DeleteProcThreadAttributeList(value); }
    } attribute_lifetime{attributes};

    HANDLE inherited[]{mapping.value, reset_event.value};
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                   sizeof(inherited), nullptr, nullptr))
        return static_cast<int>(GetLastError());

    // A reset is kept until the reader restores normal power, so a Tray that
    // replaces one the reset took down is told of it as well.
    std::atomic<bool> reset_held{false};

    struct ListenerLifetime {
        DriverEvents* value;

        ~ListenerLifetime() {
            if (value) value->Stop();
        }
    } listener{options.driver_events};

    if (options.driver_events) {
        options.driver_events->Start([&reset_held, shared = view.value, event = reset_event.value] {
            InterlockedExchange(&shared->safe_power, static_cast<LONG>(SafePower::Pending));
            reset_held.store(true);
            InterlockedExchange(&shared->driver_reset, 1);
            SetEvent(event);
        });
    }
    RecoveryPolicy policy;
    bool recovery = false;
    std::array<char, 96> uuid{};
    std::uint64_t outage_begin = AwakeMs();
    for (;;) {
        *view.value = {};
        view.value->signature = kSignature;
#ifdef GTG_FEATURE_UPDATE
        view.value->supervisor_pid = GetCurrentProcessId();
#endif
        view.value->recovery = recovery;
        memcpy(view.value->uuid, uuid.data(), uuid.size());
        view.value->identity_ready = uuid[0] != 0;
        view.value->driver_reset_event = reinterpret_cast<std::uintptr_t>(reset_event.value);
        // Only ever set here: one that arrives during these lines stays.
        if (reset_held.load()) InterlockedExchange(&view.value->driver_reset, 1);
        std::wstring command = std::format(L"\"{}\" --supervised {}", executable,
            reinterpret_cast<std::uintptr_t>(mapping.value));
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
        startup.StartupInfo.wShowWindow = static_cast<WORD>(recovery ? SW_SHOWNOACTIVATE : show_command);
        startup.lpAttributeList = attributes;
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                &startup.StartupInfo, &process)) {
            const DWORD error = GetLastError();
            logging::Error(std::format(L"SUPERVISOR launch failed error={}; no child running", error));
            // File/access failures are not driver readiness failures. Do not hide them in an infinite loop.
            return static_cast<int>(error);
        }
        Handle child(process.hProcess);
        Handle thread(process.hThread);
        view.value->child_pid = process.dwProcessId;
        if (!AssignProcessToJobObject(job.value, child.value)) {
            const DWORD error = GetLastError();
            (void)TerminateProcess(child.value, error);
            (void)WaitForSingleObject(child.value, INFINITE);
            logging::Error(std::format(L"SUPERVISOR job assignment failed error={}", error));
            return static_cast<int>(error);
        }
        if (ResumeThread(thread.value) == static_cast<DWORD>(-1)) return static_cast<int>(GetLastError());
        const auto launched = AwakeMs();
        auto last_healthy = launched;
        bool first_ready = false;
        bool first_sample_logged = false;
        bool termination_requested = false;
        logging::Info(std::format(L"SUPERVISOR child pid={} launched recovery={} outage_ms={}",
            process.dwProcessId, recovery, launched - outage_begin));
        for (;;) {
            const DWORD wait = WaitForSingleObject(child.value, 500);
            if (wait == WAIT_OBJECT_0) break;
            if (wait != WAIT_TIMEOUT) return static_cast<int>(GetLastError());
            const auto now = AwakeMs();
            if (options.driver_events) {
                const auto safe_power = static_cast<SafePower>(
                    InterlockedCompareExchange(&view.value->safe_power, 0, 0));
                if (safe_power == SafePower::Released) reset_held.store(false);
                options.driver_events->SafePowerChanged(
                    safe_power, static_cast<unsigned int>(
                                    InterlockedCompareExchange(&view.value->safe_power_w, 0, 0)));
                if (InterlockedExchange(&view.value->show_last_event, 0) != 0) {
                    options.driver_events->ShowLast();
                }
            }
            const auto first_sample = InterlockedCompareExchange64(&view.value->first_sample, 0, 0);
            if (first_sample && !first_sample_logged) {
                logging::Info(std::format(L"SUPERVISOR child pid={} first valid sample outage_ms={}",
                    process.dwProcessId, static_cast<std::uint64_t>(first_sample) - outage_begin));
                first_sample_logged = true;
            }
            const auto heartbeat = static_cast<std::uint64_t>(
                InterlockedCompareExchange64(&view.value->heartbeat, 0, 0));
            const bool pinned = InterlockedCompareExchange(&view.value->identity_ready, 0, 0) != 0;
            const bool no_gpu = InterlockedCompareExchange(&view.value->no_gpu, 0, 0) != 0;
            const bool healthy = ChildHealthy(
                now, heartbeat, InterlockedCompareExchange(&view.value->ready, 0, 0) != 0, no_gpu,
                pinned);
            policy.Observe(now, healthy);
            if (healthy) {
                last_healthy = now;
                if (!first_ready) {
                    logging::Info(
                        std::format(L"SUPERVISOR child pid={} ready outage_ms={} no_gpu={}",
                                    process.dwProcessId, now - outage_begin, no_gpu && !pinned));
                    first_ready = true;
#ifdef GTG_FEATURE_UPDATE
                    ReportReadyForUpdate(executable, no_gpu && !pinned);
#endif
                }
            }
            const bool clean = InterlockedCompareExchange(&view.value->clean_exit, 0, 0) != 0;
            const bool requested = InterlockedCompareExchange(&view.value->restart_requested, 0, 0) != 0;
            const bool fresh = InterlockedCompareExchange(&view.value->fresh_start, 0, 0) != 0;
            // Awake time excludes suspend. Low UI frame rate alone does not trip this watchdog.
            const bool stalled = now - last_healthy >= options.watchdog_ms;
            if (!termination_requested && (requested || fresh || stalled)) {
                logging::Error(std::format(
                    L"SUPERVISOR terminating child pid={} reason={} clean_exit={} ready_seen={} heartbeat_age_ms={}; protection unverified",
                    process.dwProcessId,
                    requested ? L"recovery-request"
                    : fresh   ? L"fresh-start"
                              : L"90s-no-valid-protection",
                    clean, first_ready,
                    heartbeat && now >= heartbeat ? now - heartbeat : now - launched));
                termination_requested = TerminateProcess(child.value, requested ? kRecoveryExit
                                                                      : fresh   ? kFreshStartExit
                                                                              : kHangExit) != FALSE;
                // Never create a replacement until the process handle is signaled, even if termination stalls.
                if (!termination_requested) return static_cast<int>(GetLastError());
            }
        }
        DWORD exit_code{};
        if (!GetExitCodeProcess(child.value, &exit_code)) return static_cast<int>(GetLastError());
        const bool clean = InterlockedCompareExchange(&view.value->clean_exit, 0, 0) != 0;
        logging::Warning(std::format(L"SUPERVISOR child pid={} exited code=0x{:08X} user_exit={}",
            process.dwProcessId, exit_code, clean));
        if (clean) return static_cast<int>(exit_code);
        // Nobody holds the limit now; the next Tray says when it does.
        if (options.driver_events) options.driver_events->SafePowerChanged(SafePower::Pending, 0);
        const bool pinned = InterlockedCompareExchange(&view.value->identity_ready, 0, 0) != 0;
        if (pinned) memcpy(uuid.data(), view.value->uuid, uuid.size());
        uuid.back() = 0;
        if (first_ready) outage_begin = AwakeMs();
        recovery = RelaunchAsRecovery(
            InterlockedCompareExchange(&view.value->fresh_start, 0, 0) != 0, pinned);
        if (!recovery) {
            logging::Info(L"SUPERVISOR a GPU appeared; starting a fresh Tray to protect it");
            continue;
        }
        const unsigned delay = policy.NextDelayMs();
        logging::Warning(std::format(L"SUPERVISOR waiting {} ms before fresh NVML process; protection unavailable", delay));
        Sleep(delay);
    }
}
}  // namespace gtg::supervision
