#include "drvevent/lookup.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cwchar>
#include <format>
#include <iterator>
#include <utility>

#include "drvevent/event_reader.hpp"
#include "drvevent/viewer_command.hpp"
#include "logging/logger.hpp"

namespace gtg::drvevent {
namespace {

constexpr DWORD kStopWaitMs = 2'000;
// The newest ones are enough: a machine in trouble writes hundreds at a time,
// and what counts is the last 7 days.
constexpr std::size_t kMostEvents = 5'000;
constexpr ULONGLONG kLongestReadMs = 5'000;
constexpr std::int64_t kAroundMs = 600'000;
constexpr unsigned int kMostHardwareErrors = 99;

using Stopping = std::function<bool()>;

// Reads a query to its end, newest or oldest first, until `take` has enough.
// False when the log did not answer.
bool ReadAll(const WevtApi& api, const wchar_t* channel, const std::wstring& query,
             const bool newest_first, const Stopping& stopping,
             const std::function<bool(EVT_HANDLE)>& take) {
    const EventHandle results(
        api, api.query(nullptr, channel, query.c_str(),
                       EvtQueryChannelPath |
                           (newest_first ? EvtQueryReverseDirection : EvtQueryForwardDirection)));
    if (!results) return false;

    bool more = true;
    while (more && !stopping()) {
        std::array<EVT_HANDLE, 16> events{};
        DWORD count = 0;
        if (!api.next(results.get(), static_cast<DWORD>(events.size()), events.data(), kQueryWaitMs,
                      0, &count)) {
            return GetLastError() == ERROR_NO_MORE_ITEMS;
        }
        for (DWORD i = 0; i < count; ++i) {
            const EventHandle owned(api, events[i]);
            more = more && take(owned.get());
        }
    }
    return true;
}

std::wstring RegistryText(const HKEY key, const wchar_t* path, const wchar_t* name) {
    wchar_t value[128]{};
    DWORD size = sizeof(value);
    return RegGetValueW(key, path, name, RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS
               ? value
               : L"";
}

// From the display class in the registry: asking the driver itself is no use
// while it is failing.
std::wstring DriverVersion() {
    constexpr wchar_t kClass[] =
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
    for (int i = 0; i < 32; ++i) {
        const std::wstring adapter = std::format(L"{}\\{:04}", kClass, i);
        if (RegistryText(HKEY_LOCAL_MACHINE, adapter.c_str(), L"ProviderName") != L"NVIDIA") {
            continue;
        }
        const std::wstring version =
            NvidiaVersion(RegistryText(HKEY_LOCAL_MACHINE, adapter.c_str(), L"DriverVersion"));
        if (!version.empty()) return version;
    }
    return {};
}

std::wstring WindowsVersion() {
    constexpr wchar_t kPath[] = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    std::wstring build = RegistryText(HKEY_LOCAL_MACHINE, kPath, L"CurrentBuildNumber");
    if (build.empty()) return {};
    DWORD revision = 0;
    DWORD size = sizeof(revision);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kPath, L"UBR", RRF_RT_REG_DWORD, nullptr, &revision,
                     &size) == ERROR_SUCCESS) {
        build += std::format(L".{}", revision);
    }
    return L"10.0." + build;
}

Found Read(const WevtApi& api, const bool resets_only, const Stopping& stopped) {
    const ULONGLONG until = GetTickCount64() + kLongestReadMs;
    const Stopping stopping = [&] {
        return stopped() || GetTickCount64() >= until;
    };
    Found found;
    found.facts.looked = true;
    found.facts.driver = DriverVersion();
    found.facts.windows = WindowsVersion();

    EventReader reader(api);
    std::vector<Event> events;
    const bool read = reader.ready() && ReadAll(api, nullptr, DriverFilter(std::nullopt), true,
                                                stopping, [&](const EVT_HANDLE handle) {
                                                    Event event;
                                                    if (reader.Read(handle, event))
                                                        events.push_back(std::move(event));
                                                    return events.size() < kMostEvents;
                                                });
    if (!read) {
        found.facts.unreadable = true;
        return found;
    }

    // Cut short, the log may hold more than what was read, and nothing may be
    // called the first or the only one.
    const bool cut = events.size() >= kMostEvents || stopping();
    std::reverse(events.begin(), events.end());
    std::vector<Episode> episodes = Group(events);
    const auto last = std::find_if(episodes.rbegin(), episodes.rend(), [&](const Episode& episode) {
        return !resets_only || episode.kind == Kind::Reset;
    });
    if (last == episodes.rend()) return found;
    const auto which = static_cast<std::size_t>(std::distance(last, episodes.rend())) - 1;
    if (!cut || events.front().unix_ms < last->first_ms - kHistoryMs) {
        found.facts.history = CountBack(episodes, which);
    }
    found.episode = std::move(episodes[which]);
    found.facts.records = found.episode->records;

    if (found.episode->kind == Kind::Reset) {
        unsigned int errors = 0;
        const std::wstring query = std::format(
            L"*[System[Provider[@Name='Microsoft-Windows-WHEA-Logger'] and {}]]",
            Within(found.episode->first_ms - kAroundMs, found.episode->last_ms + kAroundMs));
        if (ReadAll(api, L"System", query, false, stopping,
                    [&](EVT_HANDLE) { return ++errors < kMostHardwareErrors; }) &&
            !stopping()) {
            found.facts.hardware_errors = errors;
        }
    }

    // The Event Log's own first record of a start.
    const std::wstring query =
        std::format(L"*[System[Provider[@Name='EventLog'] and EventID=6005 and {}]]",
                    Within(found.episode->last_ms, found.episode->last_ms + 86'400'000LL));
    (void)ReadAll(api, L"System", query, false, stopping, [&](const EVT_HANDLE handle) {
        Event event;
        if (reader.Read(handle, event)) found.facts.next_start_ms = event.unix_ms;
        return false;
    });
    return found;
}

}  // namespace

struct Lookup::State {
    struct Job {
        const WevtApi* api{};
        bool resets_only{};
        std::function<void(const Found&)> done;
    };

    static void Run(const std::shared_ptr<State>& state) noexcept;
    void Do(const Job& job);

    std::atomic<bool> stopping{false};
    std::mutex mutex;
    std::optional<Job> next;
    bool running{};
    // Held around the call out, so Stop can end them for good.
    std::mutex calls;
};

void Lookup::State::Do(const Job& job) {
    const ULONGLONG started = GetTickCount64();
    Found found;
    try {
        found = Read(*job.api, job.resets_only, [this] { return stopping.load(); });
    } catch (...) {
        found = {};
        found.facts.looked = found.facts.unreadable = true;
    }

    logging::Info(std::format(L"DRIVER LOOK-UP {} ms; read={} found={} nth={} whea={}",
                              GetTickCount64() - started, !found.facts.unreadable,
                              found.episode.has_value(),
                              found.facts.history ? found.facts.history->nth : 0,
                              found.facts.hardware_errors.value_or(0)));
    std::scoped_lock lock(calls);
    if (!stopping) job.done(found);
}

void Lookup::State::Run(const std::shared_ptr<State>& state) noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"GpuThermalGuard Driver Look-up");
    for (;;) {
        Job job;
        {
            std::scoped_lock lock(state->mutex);
            if (!state->next || state->stopping) {
                state->running = false;
                return;
            }
            job = *std::exchange(state->next, std::nullopt);
        }
        try {
            state->Do(job);
        } catch (...) {
            logging::Error(L"DRIVER LOOK-UP failed: out of memory");
        }
    }
}

bool Lookup::Start(const WevtApi& api, const bool resets_only,
                   std::function<void(const Found&)> done) noexcept {
    std::scoped_lock starting(starting_);
    try {
        if (!state_) state_ = std::make_shared<State>();
        std::scoped_lock lock(state_->mutex);
        if (state_->stopping) return false;
        state_->next = State::Job{&api, resets_only, std::move(done)};
        if (state_->running) return true;

        // The one before has said under the lock that it is ending.
        if (thread_.joinable()) thread_.join();
        thread_ = std::thread([state = state_] { State::Run(state); });
        state_->running = true;
        return true;
    } catch (...) {
        if (state_) state_->next.reset();
        return false;
    }
}

void Lookup::Stop() noexcept {
    std::scoped_lock starting(starting_);
    if (!state_) return;
    state_->stopping = true;
    {
        std::scoped_lock lock(state_->calls);
    }

    if (!thread_.joinable()) return;
    if (WaitForSingleObject(thread_.native_handle(), kStopWaitMs) == WAIT_OBJECT_0) {
        thread_.join();
    } else {
        thread_.detach();
    }
}

std::wstring ProgramInFront() {
    const HWND window = GetForegroundWindow();
    if (!window) return {};
    DWORD process = 0;
    GetWindowThreadProcessId(window, &process);

    // A Store app draws in a child window of its own process.
    struct Inside {
        DWORD host;
        DWORD app;
    } inside{process, 0};

    EnumChildWindows(
        window,
        [](const HWND child, const LPARAM parameter) -> BOOL {
            auto& search = *reinterpret_cast<Inside*>(parameter);
            wchar_t name[32]{};
            GetClassNameW(child, name, 32);
            if (std::wcscmp(name, L"Windows.UI.Core.CoreWindow") != 0) return TRUE;
            DWORD owner = 0;
            GetWindowThreadProcessId(child, &owner);
            if (owner == search.host) return TRUE;
            search.app = owner;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&inside));
    if (inside.app != 0) process = inside.app;

    const HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process);
    if (!handle) return {};
    std::wstring path(32'768, L'\0');
    auto length = static_cast<DWORD>(path.size());
    const bool named = QueryFullProcessImageNameW(handle, 0, path.data(), &length) != FALSE;
    CloseHandle(handle);
    if (!named) return {};
    path.resize(length);
    return path.substr(path.find_last_of(L'\\') + 1);
}

}  // namespace gtg::drvevent
