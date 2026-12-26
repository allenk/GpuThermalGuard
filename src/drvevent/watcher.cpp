#include "drvevent/watcher.hpp"

#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <utility>

#include "drvevent/event_reader.hpp"
#include "logging/logger.hpp"

namespace gtg::drvevent {
namespace {

constexpr DWORD kStopWaitMs = 2'000;
constexpr std::uint32_t kMaxRetryMs = 60'000;

// A query or subscription that has nothing (more) to give right now.
bool IsDrained(const DWORD error) noexcept {
    return error == ERROR_NO_MORE_ITEMS || error == ERROR_TIMEOUT;
}

}  // namespace

const WevtApi* SystemWevtApi() noexcept {
    static const WevtApi api = [] {
        WevtApi loaded;
        const HMODULE module =
            LoadLibraryExW(L"wevtapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return loaded;
        const auto bind = [&](auto& function, const char* name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(
                reinterpret_cast<void*>(GetProcAddress(module, name)));
        };
        bind(loaded.subscribe, "EvtSubscribe");
        bind(loaded.query, "EvtQuery");
        bind(loaded.next, "EvtNext");
        bind(loaded.render, "EvtRender");
        bind(loaded.create_render_context, "EvtCreateRenderContext");
        bind(loaded.close, "EvtClose");
        return loaded;
    }();
    return api.subscribe && api.query && api.next && api.render && api.create_render_context &&
                   api.close
               ? &api
               : nullptr;
}

struct Watcher::State {
    explicit State(WatcherOptions given) : options(std::move(given)), api(*options.api) {}

    ~State() {
        if (stop) CloseHandle(stop);
        if (signal) CloseHandle(signal);
    }

    State(const State&) = delete;
    State& operator=(const State&) = delete;

    void Run();
    [[nodiscard]] bool Subscribe();
    [[nodiscard]] bool Drain(EventReader& reader);
    [[nodiscard]] bool CatchUp(EventReader& reader, unsigned int& handled);
    [[nodiscard]] std::optional<std::uint64_t> EdgeRecord(EventReader& reader, bool newest);
    unsigned int Handle(EventReader& reader, EVT_HANDLE* events, DWORD count);
    void SaveMark(std::uint64_t value);

    [[nodiscard]] bool Stopping() const noexcept {
        return WaitForSingleObject(stop, 0) == WAIT_OBJECT_0;
    }

    WatcherOptions options;
    const WevtApi& api;
    HANDLE stop{};
    HANDLE signal{};
    // Held around every call out, so Stop can end them for good.
    std::mutex calls;
    bool silenced{};

    EVT_HANDLE subscription{};
    std::optional<std::uint64_t> mark;
};

bool Watcher::Start(WatcherOptions options) noexcept {
    Stop();
    if (!options.api || !options.on_event) return false;

    try {
        auto state = std::make_shared<State>(std::move(options));
        state->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        // Signalled from the start: the service signals a subscription only
        // after it has once been read down to its end.
        state->signal = CreateEventW(nullptr, TRUE, TRUE, nullptr);
        if (!state->stop || !state->signal) return false;
        thread_ = std::thread([state] {
            try {
                state->Run();
            } catch (...) {
                logging::Error(L"DRIVER EVENTS stopped listening: out of memory");
            }
        });
        state_ = std::move(state);
        return true;
    } catch (...) {
        return false;
    }
}

void Watcher::Stop() noexcept {
    if (!state_) return;
    SetEvent(state_->stop);
    {
        std::scoped_lock lock(state_->calls);
        state_->silenced = true;
    }

    if (WaitForSingleObject(thread_.native_handle(), kStopWaitMs) == WAIT_OBJECT_0) {
        thread_.join();
    } else {
        thread_.detach();
    }
    state_.reset();
}

void Watcher::State::Run() {
    (void)SetThreadDescription(GetCurrentThread(), L"GpuThermalGuard Driver Events");
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    EventReader reader(api);
    if (!reader.ready()) {
        logging::Error(
            std::format(L"DRIVER EVENTS cannot read the event log (Win32 {})", GetLastError()));
        return;
    }
    if (options.load_mark) mark = options.load_mark();

    std::uint32_t retry = options.retry_ms;
    bool failing = false;
    bool settled = false;
    while (!Stopping()) {
        // Subscribe first, then read what is already there: a record written in
        // between is in both, and the mark drops the second copy.
        unsigned int late = 0;
        if (!Subscribe() || !CatchUp(reader, late)) {
            const DWORD error = GetLastError();
            if (!failing) {
                logging::Warning(
                    std::format(L"DRIVER EVENTS not listening (Win32 {}); trying again", error));
            }
            failing = true;
            if (WaitForSingleObject(stop, retry) == WAIT_OBJECT_0) break;
            retry = std::min(retry * 2, kMaxRetryMs);
            continue;
        }
        logging::Info(std::format(L"DRIVER EVENTS listening; last record={} read at start={}",
                                  mark.value_or(0), late));
        failing = false;
        retry = options.retry_ms;
        if (!std::exchange(settled, true)) {
            std::scoped_lock lock(calls);
            if (!silenced && options.on_caught_up) options.on_caught_up();
        }

        for (;;) {
            HANDLE waits[]{stop, signal};
            const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, options.audit_ms);
            if (wait == WAIT_OBJECT_0 + 1) {
                ResetEvent(signal);
                if (!Drain(reader)) break;
            } else if (wait == WAIT_TIMEOUT) {
                unsigned int missed = 0;
                const bool read = CatchUp(reader, missed);
                if (missed > 0) {
                    logging::Warning(std::format(
                        L"DRIVER EVENTS the subscription missed {} records; starting a new one",
                        missed));
                }
                if (!read || missed > 0) break;
            } else {
                break;
            }
        }
    }
    if (subscription) (void)api.close(subscription);
    subscription = nullptr;
}

bool Watcher::State::Subscribe() {
    if (subscription) (void)api.close(subscription);
    SetEvent(signal);
    subscription = api.subscribe(nullptr, signal, nullptr, DriverFilter(std::nullopt).c_str(),
                                 nullptr, nullptr, nullptr, EvtSubscribeToFutureEvents);
    return subscription != nullptr;
}

bool Watcher::State::Drain(EventReader& reader) {
    for (;;) {
        EVT_HANDLE events[16]{};
        DWORD count = 0;
        if (!api.next(subscription, 16, events, 0, 0, &count)) {
            const DWORD error = GetLastError();
            if (IsDrained(error)) return true;
            logging::Warning(std::format(
                L"DRIVER EVENTS the subscription ended (Win32 {}); starting a new one", error));
            return false;
        }
        (void)Handle(reader, events, count);
        if (Stopping()) return true;
    }
}

bool Watcher::State::CatchUp(EventReader& reader, unsigned int& handled) {
    // Taken before the query, which therefore sees everything up to it.
    const auto newest = EdgeRecord(reader, true);
    if (!newest) return false;
    if (!mark) {
        SaveMark(*newest);
        return true;
    }

    if (*newest < *mark) {
        logging::Warning(L"DRIVER EVENTS the System log was cleared since the last record read");
        mark = 0;
    } else if (const auto oldest = EdgeRecord(reader, false); oldest && *oldest > *mark + 1) {
        logging::Warning(std::format(
            L"DRIVER EVENTS the System log no longer holds records {}-{}; anything in them is "
            L"unknown",
            *mark + 1, *oldest - 1));
    }

    const EventHandle results(api, api.query(nullptr, nullptr, DriverFilter(mark).c_str(),
                                             EvtQueryChannelPath | EvtQueryForwardDirection));
    if (!results) return false;
    for (;;) {
        EVT_HANDLE events[16]{};
        DWORD count = 0;
        if (!api.next(results.get(), 16, events, kQueryWaitMs, 0, &count)) {
            if (GetLastError() != ERROR_NO_MORE_ITEMS) return false;
            break;
        }
        handled += Handle(reader, events, count);
        if (Stopping()) return true;
    }
    if (*newest > *mark) SaveMark(*newest);
    return true;
}

std::optional<std::uint64_t> Watcher::State::EdgeRecord(EventReader& reader, const bool newest) {
    const EventHandle results(
        api, api.query(nullptr, L"System", L"*",
                       EvtQueryChannelPath |
                           (newest ? EvtQueryReverseDirection : EvtQueryForwardDirection)));
    if (!results) return std::nullopt;
    EVT_HANDLE handle{};
    DWORD count = 0;
    if (!api.next(results.get(), 1, &handle, kQueryWaitMs, 0, &count)) {
        // An empty log: nothing has been written since it was cleared.
        return GetLastError() == ERROR_NO_MORE_ITEMS ? std::optional<std::uint64_t>(0)
                                                     : std::nullopt;
    }
    const EventHandle first(api, handle);
    Event event;
    if (!reader.Read(first.get(), event)) return std::nullopt;
    return event.record;
}

unsigned int Watcher::State::Handle(EventReader& reader, EVT_HANDLE* events, const DWORD count) {
    unsigned int handled = 0;
    std::uint64_t last = mark.value_or(0);
    for (DWORD i = 0; i < count; ++i) {
        const EventHandle owned(api, events[i]);
        Event event;
        if (!reader.Read(owned.get(), event) || event.record <= last) continue;
        last = event.record;
        ++handled;

        std::scoped_lock lock(calls);
        if (!silenced) options.on_event(event);
    }
    // After the events themselves: the registry is slower than the alert.
    if (handled > 0) SaveMark(last);
    return handled;
}

void Watcher::State::SaveMark(const std::uint64_t value) {
    mark = value;
    std::scoped_lock lock(calls);
    if (!silenced && options.save_mark) options.save_mark(value);
}

}  // namespace gtg::drvevent
