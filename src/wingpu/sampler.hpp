#pragma once

// The thread that reads Windows' own GPU readings on a machine without an
// NVIDIA GPU. One reading costs 2 ms on a discrete card and 5-6 ms on an
// integrated one, almost all of it the per-engine statistics, which is why it
// is not done on the UI tick. It exists only on such a machine, reads once a
// second in background mode, and the UI takes the latest reading with a
// try-lock and never waits. It holds no NVML session and shares nothing with
// protection: what it reads is shown, never acted on.

#include "wingpu/d3dkmt.hpp"

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gtg::wingpu {

// Which readings this machine's adapter gives, found once when it is opened.
struct Sources {
    bool gpu{};
    bool vram{};
    bool temperature{};

    [[nodiscard]] bool any() const noexcept { return gpu || vram || temperature; }
};

struct Reading {
    std::uint64_t taken_ms{};   // GetTickCount64 when it was read
    std::optional<double> gpu_percent;
    std::optional<Memory> memory;
    std::optional<double> temperature_c;
};

class Sampler {
public:
    Sampler() = default;
    Sampler(const Sampler&) = delete;
    Sampler& operator=(const Sampler&) = delete;

    ~Sampler() { Stop(); }

    // Opens the adapter on the calling thread (a few milliseconds, once) and,
    // when it has anything to read, starts the thread. Returns what it found;
    // nothing when there is no hardware adapter, as in a VM with Basic Render.
    Sources Start() {
        Stop();
        api_ = ResolveApi();
        std::vector<Adapter> adapters = OpenAdapters(api_);
        std::vector<AdapterFacts> facts;
        facts.reserve(adapters.size());
        for (const Adapter& adapter : adapters)
            facts.push_back(adapter.facts);
        const auto chosen = ChooseAdapter(facts);
        if (!chosen) {
            CloseAdapters(api_, adapters);
            return {};
        }
        adapter_ = adapters[*chosen];
        adapters.erase(adapters.begin() + static_cast<std::ptrdiff_t>(*chosen));
        CloseAdapters(api_, adapters);
        open_ = true;

        Sources sources;
        if (const auto shape = QueryShape(api_, adapter_.luid)) {
            shape_ = *shape;
            previous_ = QueryNodeTimes(api_, adapter_.luid, shape_.nodes);
            previous_time_ = Now100ns();
            sources.gpu = !previous_.empty();
            sources.vram =
                AdapterMemory(QuerySegments(api_, adapter_.luid, shape_.segments), adapter_.facts)
                    .has_value();
        }
        // A driver either reports the sensor or answers zero; one that answers
        // zero now is taken not to have it, so the record does not come and go.
        if (const auto perf = QueryPerfData(api_, adapter_.handle)) {
            sources.temperature = TemperatureC(perf->Temperature).has_value();
        }
        sources_ = sources;
        if (!sources.any()) {
            CloseAdapter();
            return sources;
        }
        stopping_ = false;
        thread_ = std::thread([this] { Run(); });
        return sources;
    }

    void Stop() noexcept {
        if (thread_.joinable()) {
            {
                std::lock_guard<std::mutex> lock(wake_mutex_);
                stopping_ = true;
            }
            wake_.notify_all();
            // A read is a few kernel queries, so the join is short.
            thread_.join();
        }
        CloseAdapter();
        std::lock_guard<std::mutex> lock(latest_mutex_);
        latest_.reset();
    }

    [[nodiscard]] bool Running() const noexcept { return thread_.joinable(); }

    // The newest reading without waiting: nothing while the thread is
    // publishing or before its first read.
    [[nodiscard]] std::optional<Reading> TryLatest() const {
        std::unique_lock<std::mutex> lock(latest_mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return std::nullopt;
        return latest_;
    }

    [[nodiscard]] const std::wstring& adapter_name() const noexcept { return adapter_.name; }

    [[nodiscard]] Sources sources() const noexcept { return sources_; }

private:
    void Run() {
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(wake_mutex_);
                if (wake_.wait_for(lock, std::chrono::seconds(1), [this] { return stopping_; })) {
                    break;
                }
            }
            Reading reading = ReadOnce();
            std::lock_guard<std::mutex> lock(latest_mutex_);
            latest_ = std::move(reading);
        }
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    }

    Reading ReadOnce() {
        Reading reading;
        if (sources_.gpu) {
            std::vector<std::uint64_t> times = QueryNodeTimes(api_, adapter_.luid, shape_.nodes);
            const std::uint64_t now = Now100ns();
            if (!times.empty()) {
                reading.gpu_percent = BusiestNodePercent(previous_, times, now - previous_time_);
                previous_ = std::move(times);
                previous_time_ = now;
            }
        }
        if (sources_.vram) {
            reading.memory =
                AdapterMemory(QuerySegments(api_, adapter_.luid, shape_.segments), adapter_.facts);
        }
        if (sources_.temperature) {
            if (const auto perf = QueryPerfData(api_, adapter_.handle)) {
                reading.temperature_c = TemperatureC(perf->Temperature);
            }
        }
        reading.taken_ms = GetTickCount64();
        return reading;
    }

    void CloseAdapter() noexcept {
        if (!open_) return;
        std::vector<Adapter> one{adapter_};
        CloseAdapters(api_, one);
        open_ = false;
    }

    Api api_;
    Adapter adapter_;
    bool open_{false};
    Shape shape_;
    Sources sources_;
    std::vector<std::uint64_t> previous_;
    std::uint64_t previous_time_{};
    std::thread thread_;
    std::mutex wake_mutex_;
    std::condition_variable wake_;
    bool stopping_{false};
    mutable std::mutex latest_mutex_;
    std::optional<Reading> latest_;
};

}  // namespace gtg::wingpu
