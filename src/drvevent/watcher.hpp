#pragma once

#include <windows.h>

#include <winevt.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "drvevent/classify.hpp"

// Hears the GPU driver's own reports in the Windows System log.
//
// One thread that sleeps on a subscription the Event Log service filters, so an
// idle machine costs nothing: the service signals an event only when a matching
// record is written. It runs at THREAD_PRIORITY_HIGHEST because the record it
// waits for is written while the machine is in trouble, often with every
// processor busy; it is awake for the milliseconds it takes to read one.
//
// A subscription can go deaf without saying so (the Event Log service
// restarted, the log was cleared), so every ten minutes the thread also asks
// the log itself for anything newer than the last record it handled.
namespace gtg::drvevent {

// The Event Log functions, so a test can stand in for them. In GTG they come
// from wevtapi.dll in System32, loaded at run time.
struct WevtApi {
    decltype(&::EvtSubscribe) subscribe{};
    decltype(&::EvtQuery) query{};
    decltype(&::EvtNext) next{};
    decltype(&::EvtRender) render{};
    decltype(&::EvtCreateRenderContext) create_render_context{};
    decltype(&::EvtClose) close{};
};

// Null when this Windows does not have them. The DLL stays loaded.
[[nodiscard]] const WevtApi* SystemWevtApi() noexcept;

struct WatcherOptions {
    const WevtApi* api{};
    std::uint32_t audit_ms{600'000};
    // After a subscription fails; doubles up to a minute.
    std::uint32_t retry_ms{5'000};

    // The last record handled by any earlier run; none on the very first, which
    // only sets it: what the log held before GTG was here is not news.
    std::function<std::optional<std::uint64_t>()> load_mark;
    std::function<void(std::uint64_t)> save_mark;
    // Called on the watcher's thread, in the log's order, once per record.
    std::function<void(const Event&)> on_event;
    // Once, on the same thread, when everything written before the start has
    // been handled.
    std::function<void()> on_caught_up;
};

class Watcher {
public:
    Watcher() = default;

    ~Watcher() { Stop(); }

    Watcher(const Watcher&) = delete;
    Watcher& operator=(const Watcher&) = delete;

    [[nodiscard]] bool Start(WatcherOptions options) noexcept;
    // Waits at most 2 s for a read in progress. A thread still inside the Event
    // Log service then keeps only the state it shares, and calls nothing back.
    void Stop() noexcept;

private:
    struct State;

    std::shared_ptr<State> state_;
    std::thread thread_;
};

}  // namespace gtg::drvevent
