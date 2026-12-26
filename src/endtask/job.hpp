#pragma once

// The thread that ends the process a reader chose in Details. One job at a
// time, started by the UI thread, which never waits for it: it reads Busy()
// and Take() on its poll timer. The job is bounded -- the polite wait, then
// the force wait -- and every wait also listens for the cancel event that
// destroying the Job sets, so GTG exiting never waits for it and never forces
// anything. It runs at normal priority, not in background mode: it exists for
// the moment the machine is starved, and a background thread queues behind
// exactly the load it is meant to end. It holds no NVML session and shares
// nothing with protection or the sampler.

#include "endtask/rules.hpp"
#include "logging/logger.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace gtg::endtask {

// Two file names compared as the file system compares them.
[[nodiscard]] inline bool SameFileName(const std::wstring_view a,
                                       const std::wstring_view b) noexcept {
    if (a.empty() || b.empty()) return false;
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// The file name GTG runs as. Every GTG process -- the supervisor, the Tray,
// the Service, the overlay helper -- runs this one executable.
[[nodiscard]] inline std::wstring OwnImageName() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length =
            GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) return {};
        if (length < path.size()) {
            path.resize(length);
            break;
        }
        if (path.size() >= 32'768) return {};
        path.resize(path.size() * 2);
    }
    return std::wstring(FileNameOf(path));
}

// A process's visible, unowned top-level windows: its main windows, the ones
// whose X the reader would press. Asking about a window sends it nothing, so
// a hung one cannot hold this up.
[[nodiscard]] inline std::vector<HWND> MainWindowsOf(const DWORD pid) {
    struct Search {
        DWORD pid;
        std::vector<HWND> found;
    } search{pid, {}};

    EnumWindows(
        [](HWND window, const LPARAM context) -> BOOL {
            auto& found = *reinterpret_cast<Search*>(context);
            DWORD owner = 0;
            GetWindowThreadProcessId(window, &owner);
            if (owner != found.pid || IsWindowVisible(window) == FALSE ||
                GetWindow(window, GW_OWNER) != nullptr) {
                return TRUE;
            }
            try {
                found.found.push_back(window);
            } catch (...) {
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    return std::move(search.found);
}

// The real answers, for one job.
class WindowsOs final : public Os {
public:
    WindowsOs(const HANDLE cancel, std::wstring protected_name)
        : cancel_(cancel), protected_(std::move(protected_name)) {}

    ~WindowsOs() override {
        if (process_ != nullptr) CloseHandle(process_);
    }

    WindowsOs(const WindowsOs&) = delete;
    WindowsOs& operator=(const WindowsOs&) = delete;

    Opened Open(const Target& target) override {
        pid_ = target.pid;
        if (target.pid == 0 || target.created == 0) return Opened::Gone;
        // The handle pins the process: while it is open the id cannot pass to
        // another process, so everything after this is about the one checked.
        // On the process token: protected processes stay protected.
        constexpr DWORD kQuery = PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE;
        process_ = OpenProcess(kQuery | PROCESS_TERMINATE, FALSE, target.pid);
        can_terminate_ = process_ != nullptr;
        if (process_ == nullptr) {
            if (GetLastError() == ERROR_INVALID_PARAMETER) return Opened::Gone;
            // Asking may still be allowed where ending is not.
            process_ = OpenProcess(kQuery, FALSE, target.pid);
            if (process_ == nullptr) {
                return GetLastError() == ERROR_INVALID_PARAMETER ? Opened::Gone : Opened::Denied;
            }
        }
        FILETIME creation{};
        FILETIME exit{};
        FILETIME kernel{};
        FILETIME user{};
        // Not verified is not acted on.
        if (GetProcessTimes(process_, &creation, &exit, &kernel, &user) == FALSE)
            return Opened::Denied;
        const std::uint64_t created =
            (static_cast<std::uint64_t>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
        if (created != target.created) return Opened::Gone;
        if (WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) return Opened::Gone;
        return Opened::Ok;
    }

    Facts Inspect() override {
        Facts facts;
        std::wstring image(MAX_PATH, L'\0');
        for (;;) {
            DWORD length = static_cast<DWORD>(image.size());
            if (QueryFullProcessImageNameW(process_, 0, image.data(), &length) != FALSE) {
                image.resize(length);
                break;
            }
            if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || image.size() >= 32'768) {
                image.clear();
                break;
            }
            image.resize(image.size() * 2);
        }
        facts.has_image = IsImagePath(image);
        facts.image = std::move(image);
        // A flag that cannot be read counts as set.
        BOOL critical = FALSE;
        facts.critical = IsProcessCritical(process_, &critical) == FALSE || critical != FALSE;
        facts.gtg = pid_ == GetCurrentProcessId() ||
                    (facts.has_image && SameFileName(FileNameOf(facts.image), protected_));
        DWORD shell = 0;
        if (const HWND window = GetShellWindow(); window != nullptr)
            GetWindowThreadProcessId(window, &shell);
        facts.shell = shell != 0 && shell == pid_;
        return facts;
    }

    // Posted, never sent: SendMessage would wait on a hung window.
    int AskToClose() override {
        int asked = 0;
        for (const HWND window : MainWindowsOf(pid_)) {
            if (PostMessageW(window, WM_CLOSE, 0, 0) != FALSE) ++asked;
        }
        return asked;
    }

    Waited Wait(const std::uint32_t ms) override {
        const HANDLE handles[]{process_, cancel_};
        const DWORD count = cancel_ != nullptr ? 2 : 1;
        switch (WaitForMultipleObjects(count, handles, FALSE, ms)) {
            case WAIT_OBJECT_0:
                return Waited::Exited;
            case WAIT_OBJECT_0 + 1:
                return Waited::Cancelled;
            default:
                // Timed out, or the wait failed: the cautious answer either way.
                return Waited::TimedOut;
        }
    }

    bool Hung() override {
        for (const HWND window : MainWindowsOf(pid_)) {
            if (IsHungAppWindow(window) != FALSE) return true;
        }
        return false;
    }

    Terminated Terminate() override {
        if (!can_terminate_) return Terminated::Denied;
        if (TerminateProcess(process_, 1) != FALSE) return Terminated::Ok;
        // A process that has already exited refuses to be terminated; it is
        // gone, which is what was asked.
        return WaitForSingleObject(process_, 0) == WAIT_OBJECT_0 ? Terminated::Ok
                                                                 : Terminated::Denied;
    }

private:
    HANDLE cancel_{};
    std::wstring protected_;
    DWORD pid_{};
    HANDLE process_{};
    bool can_terminate_{};
};

// One job at a time on a thread of its own. Destroying the Job cancels a
// running one and joins it, which every wait answers at once.
class Job {
public:
    // `protected_name` is the executable file name never ended: GTG's own.
    explicit Job(std::wstring protected_name = OwnImageName())
        : protected_(std::move(protected_name)) {}

    ~Job() {
        if (cancel_ != nullptr) SetEvent(cancel_);
        if (thread_.joinable()) thread_.join();
        if (cancel_ != nullptr) CloseHandle(cancel_);
    }

    Job(const Job&) = delete;
    Job& operator=(const Job&) = delete;

    // Starts ending `target`. False while a job runs, or when the thread or
    // its event cannot be made.
    [[nodiscard]] bool Start(Target target, const Mode mode, const Timings timings = {}) noexcept {
        if (state_.load(std::memory_order_acquire) == State::Running) return false;
        // A finished job's thread: the join returns at once.
        if (thread_.joinable()) thread_.join();
        if (cancel_ == nullptr) {
            cancel_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (cancel_ == nullptr) return false;
        }
        ResetEvent(cancel_);
        state_.store(State::Running, std::memory_order_release);
        try {
            thread_ = std::thread([this, target = std::move(target), mode, timings]() noexcept {
                const std::uint64_t started = GetTickCount64();
                Report report;
                report.mode = mode;
                try {
                    WindowsOs os(cancel_, protected_);
                    report = Run(os, target, mode, timings);
                } catch (...) {
                    report.outcome = Outcome::Failed;
                }
                report.elapsed_ms = GetTickCount64() - started;
                Record(target, report);
                report_ = std::move(report);
                state_.store(State::Finished, std::memory_order_release);
            });
        } catch (...) {
            state_.store(State::Idle, std::memory_order_release);
            return false;
        }
        return true;
    }

    [[nodiscard]] bool Busy() const noexcept {
        return state_.load(std::memory_order_acquire) == State::Running;
    }

    // The finished job's report, once. Nothing while it runs, or once taken.
    [[nodiscard]] std::optional<Report> Take() noexcept {
        if (state_.load(std::memory_order_acquire) != State::Finished) return std::nullopt;
        std::optional<Report> taken;
        try {
            taken = std::move(report_);
        } catch (...) {
        }
        state_.store(State::Idle, std::memory_order_release);
        return taken;
    }

private:
    enum class State : std::uint8_t { Idle, Running, Finished };

    // One line for every job, through the try-only admission: ending a
    // process changes the machine, and someone asking later why a program
    // disappeared deserves to find it. Written whether or not anyone is still
    // looking at the indicator.
    static void Record(const Target& target, const Report& report) noexcept {
        try {
            (void)logging::TryInfo(std::format(
                L"end process: pid={} created={} name=\"{}\" image=\"{}\" mode={} asked={} "
                L"forced={} outcome={} refusal={} elapsed_ms={}",
                target.pid, target.created, LogText(target.name), LogText(report.image),
                report.mode == Mode::Force ? L"force" : L"polite", report.asked,
                report.forced ? 1 : 0, OutcomeToken(report.outcome), RefusalToken(report.refusal),
                report.elapsed_ms));
        } catch (...) {
        }
    }

    std::wstring protected_;
    HANDLE cancel_{};
    std::thread thread_;
    std::atomic<State> state_{State::Idle};
    Report report_;
};

}  // namespace gtg::endtask
