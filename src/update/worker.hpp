#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

// The updater's background steps, one at a time, and what happens to one that
// does not come back.
//
// A read from a UNC source has no time limit of its own: when the connection
// to the share drops while a call is being made, the SMB client can keep that
// call blocked for hours (seen: 17 hours, until the GTG was restarted). The UI
// never waits for a step; it takes the result with a try-lock on its tick.
// A step past its limit is left behind: its synchronous I/O is cancelled if
// the system can cancel it, its result is never taken, and no new step starts
// until it has ended, so at most one thread is ever left waiting on a stalled
// share.
namespace gtg::update {

// How a step past its limit was left behind.
struct LeftBehind {
    // CancelSynchronousIo cancelled a call the thread was blocked in.
    bool cancelled{};
    // Why not, when it did not: ERROR_NOT_FOUND when the thread was in no
    // cancellable call.
    DWORD error{};
};

template <typename Result>
class Worker {
public:
    Worker() = default;

    ~Worker() { Release(); }

    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    // Starts a step: `job` runs on its own thread, in background mode if asked.
    // A limit of 0 is none. False, and nothing started, while a step left
    // behind has not ended.
    bool Launch(std::function<Result()> job, const bool background, const std::uint64_t now_ms,
                const std::uint64_t limit_ms) {
        if (BehindRunning()) return false;
        // The previous step delivered its result before this one could be
        // asked for, so its thread is ending.
        if (running_.joinable()) running_.join();
        box_ = std::make_shared<Box>();
        started_ms_ = now_ms;
        limit_ms_ = limit_ms;
        running_ = std::thread([box = box_, job = std::move(job), background] {
            if (background)
                (void)SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
            std::optional<Result> result;
            try {
                result.emplace(job());
            } catch (...) {
                // Only running out of memory can raise here.
                result.emplace();
            }
            if (background) (void)SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
            std::scoped_lock lock(box->mutex);
            box->result = std::move(result);
        });
        return true;
    }

    // The running step's result once it has one; never waits for it.
    [[nodiscard]] std::optional<Result> Take() {
        if (!box_) return std::nullopt;
        std::optional<Result> result;
        {
            std::unique_lock lock(box_->mutex, std::try_to_lock);
            if (!lock.owns_lock() || !box_->result) return std::nullopt;
            result.swap(box_->result);
        }
        box_.reset();
        if (running_.joinable()) running_.join();
        return result;
    }

    // Leaves the running step behind once it is past its limit and has no
    // result yet. The tray reads its clock once, at the start of its tick, and
    // a step can start later in that tick: a reading from before the step
    // started is no time at all, not the wrap-around of a negative difference.
    [[nodiscard]] std::optional<LeftBehind> LeaveIfOverdue(const std::uint64_t now_ms) {
        if (!box_ || !running_.joinable() || limit_ms_ == 0) return std::nullopt;
        if (now_ms < started_ms_ || now_ms - started_ms_ < limit_ms_) return std::nullopt;
        {
            std::unique_lock lock(box_->mutex, std::try_to_lock);
            // Finished, or finishing: taken on the next tick.
            if (!lock.owns_lock() || box_->result) return std::nullopt;
        }
        LeftBehind left;
        left.cancelled = CancelSynchronousIo(running_.native_handle()) != FALSE;
        if (!left.cancelled) left.error = GetLastError();
        // No step starts while one left behind runs, so one held here has
        // ended; never wait for it all the same.
        Let(behind_, 0);
        // It writes its result into a box nobody reads any more.
        box_.reset();
        behind_ = std::move(running_);
        return left;
    }

    // True once, when the step left behind has ended; it is joined then.
    [[nodiscard]] bool ReapBehind() {
        if (!behind_.joinable()) return false;
        if (WaitForSingleObject(behind_.native_handle(), 0) != WAIT_OBJECT_0) return false;
        behind_.join();
        return true;
    }

    // A step left behind that has not ended yet.
    [[nodiscard]] bool BehindRunning() {
        return behind_.joinable() &&
               WaitForSingleObject(behind_.native_handle(), 0) != WAIT_OBJECT_0;
    }

    // Waits at most wait_ms for the running step and returns its result if it
    // has one by then. A step still running, and one left behind, are
    // detached with the state they share.
    [[nodiscard]] std::optional<Result> Finish(const DWORD wait_ms) {
        std::optional<Result> result;
        if (running_.joinable() &&
            WaitForSingleObject(running_.native_handle(), wait_ms) == WAIT_OBJECT_0) {
            result = Take();
        }
        Release();
        return result;
    }

private:
    // Joins a thread that has ended within wait_ms and detaches one that has
    // not.
    static void Let(std::thread& thread, const DWORD wait_ms) noexcept {
        if (!thread.joinable()) return;
        if (WaitForSingleObject(thread.native_handle(), wait_ms) == WAIT_OBJECT_0) {
            thread.join();
        } else {
            thread.detach();
        }
    }

    void Release() noexcept {
        Let(running_, 0);
        Let(behind_, 0);
        box_.reset();
    }

    struct Box {
        std::mutex mutex;
        std::optional<Result> result;
    };

    std::thread running_;
    std::thread behind_;
    // The running step's; a new one for each step, so a step left behind can
    // never hand its result to the next.
    std::shared_ptr<Box> box_;
    std::uint64_t started_ms_{};
    std::uint64_t limit_ms_{};
};

}  // namespace gtg::update
