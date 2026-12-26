#include "ckp/watcher.hpp"

#include <windows.h>

#include <array>
#include <format>
#include <string_view>
#include <utility>

#include "logging/logger.hpp"

namespace gtg::ckp {
namespace {

class Handle {
public:
    explicit Handle(const HANDLE handle) noexcept : handle_(handle) {}

    ~Handle() {
        if (Valid()) CloseHandle(handle_);
    }

    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    [[nodiscard]] bool Valid() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }

private:
    HANDLE handle_;
};

std::wstring DefaultPipe() {
    // cmdkeeper names its pipe from USERNAME, so GTG reads the same variable;
    // an elevated GTG of the same user has the same one.
    std::array<wchar_t, 256> user{};
    const DWORD length =
        GetEnvironmentVariableW(L"USERNAME", user.data(), static_cast<DWORD>(user.size()));
    if (length == 0 || length >= user.size()) return PipeNameFor(L"user");
    return PipeNameFor(std::wstring_view(user.data(), length));
}

bool SameFileName(const std::wstring_view path, const std::wstring_view expected) noexcept {
    const auto slash = path.find_last_of(L"\\/");
    const std::wstring_view file = slash == std::wstring_view::npos ? path : path.substr(slash + 1);
    return CompareStringOrdinal(file.data(), static_cast<int>(file.size()), expected.data(),
                                static_cast<int>(expected.size()), TRUE) == CSTR_EQUAL;
}

// Whether the pipe's server runs `image`.
bool ServerRuns(const HANDLE pipe, const std::wstring_view image) noexcept {
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid) || pid == 0) return false;
    const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process.Valid()) return false;
    std::array<wchar_t, MAX_PATH * 2> path{};
    DWORD length = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process.Get(), 0, path.data(), &length)) return false;
    return SameFileName(std::wstring_view(path.data(), length), image);
}

enum class Waited { Done, Timeout, Stopped, Failed };

// Finishes an overlapped operation by `deadline` (GetTickCount64), or by the
// stop event. A timeout or a stop cancels it and waits for the cancellation,
// so the buffer and the OVERLAPPED are never released under it.
Waited Finish(const HANDLE pipe, OVERLAPPED& overlapped, const HANDLE stop,
              const ULONGLONG deadline, DWORD& transferred, DWORD& error) noexcept {
    const ULONGLONG now = GetTickCount64();
    const DWORD remaining = deadline > now ? static_cast<DWORD>(deadline - now) : 0;
    const HANDLE handles[2]{overlapped.hEvent, stop};
    const DWORD count = stop != nullptr ? 2 : 1;
    const DWORD waited = WaitForMultipleObjects(count, handles, FALSE, remaining);
    if (waited == WAIT_OBJECT_0) {
        if (GetOverlappedResult(pipe, &overlapped, &transferred, FALSE)) return Waited::Done;
        error = GetLastError();
        // A message-mode pipe's message longer than the buffer: the part read
        // is there, and the rest follows on the next read.
        return error == ERROR_MORE_DATA ? Waited::Done : Waited::Failed;
    }
    (void)CancelIoEx(pipe, &overlapped);
    (void)GetOverlappedResult(pipe, &overlapped, &transferred, TRUE);
    transferred = 0;
    if (waited == WAIT_OBJECT_0 + 1) return Waited::Stopped;
    error = waited == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
    return waited == WAIT_TIMEOUT ? Waited::Timeout : Waited::Failed;
}

// The server closed its end: everything it wrote has been read. A server that
// disconnects rather than closes reports ERROR_PIPE_NOT_CONNECTED.
bool EndOfAnswer(const DWORD error) noexcept {
    return error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF ||
           error == ERROR_PIPE_NOT_CONNECTED;
}

ReadResult Fail(const ReadOutcome outcome, const DWORD error, std::string reason = {}) {
    ReadResult result;
    result.outcome = outcome;
    result.error = error;
    result.reason = std::move(reason);
    return result;
}

ReadResult FromWait(const Waited waited, const DWORD error, const char* step) {
    if (waited == Waited::Stopped) return Fail(ReadOutcome::Stopped, 0);
    return Fail(ReadOutcome::Failed, error,
                std::string(step) + (waited == Waited::Timeout ? " timed out" : " failed"));
}

std::int64_t UnixMs() noexcept {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const auto ticks = (static_cast<std::int64_t>(now.dwHighDateTime) << 32) |
                       static_cast<std::int64_t>(now.dwLowDateTime);
    return (ticks - 116'444'736'000'000'000LL) / 10'000;
}

const wchar_t* OutcomeName(const ReadOutcome outcome) noexcept {
    switch (outcome) {
        case ReadOutcome::Ok:
            return L"ok";
        case ReadOutcome::Absent:
            return L"absent";
        case ReadOutcome::Busy:
            return L"busy";
        case ReadOutcome::Refused:
            return L"refused";
        case ReadOutcome::Failed:
            return L"failed";
        case ReadOutcome::Malformed:
            return L"malformed";
        case ReadOutcome::Stopped:
            return L"stopped";
    }
    return L"?";
}

}  // namespace

ReadResult ReadStatusOnce(const Options& options, void* const stop_event) noexcept {
    try {
        const HANDLE stop = static_cast<HANDLE>(stop_event);
        const std::wstring name = options.pipe.empty() ? DefaultPipe() : options.pipe;
        // Identification only: the server learns who GTG is and cannot
        // impersonate it. GTG runs elevated; without this a program that
        // created the pipe first could act with GTG's token.
        const Handle pipe(CreateFileW(
            name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
        if (!pipe.Valid()) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND) return Fail(ReadOutcome::Absent, error);
            if (error == ERROR_PIPE_BUSY) return Fail(ReadOutcome::Busy, error);
            return Fail(ReadOutcome::Failed, error, "connect failed");
        }
        if (!options.server_image.empty() && !ServerRuns(pipe.Get(), options.server_image)) {
            return Fail(ReadOutcome::Refused, 0, "the server is not the expected program");
        }
        const Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!event.Valid()) return Fail(ReadOutcome::Failed, GetLastError(), "no event");
        const ULONGLONG deadline = GetTickCount64() + options.deadline_ms;

        const std::string request =
            std::format("{{\"op\":\"status\",\"by\":{{\"client\":\"gtg\",\"pid\":{}}}}}\n",
                        GetCurrentProcessId());
        OVERLAPPED overlapped{};
        overlapped.hEvent = event.Get();
        DWORD transferred = 0;
        DWORD error = 0;
        if (!WriteFile(pipe.Get(), request.data(), static_cast<DWORD>(request.size()), nullptr,
                       &overlapped) &&
            GetLastError() != ERROR_IO_PENDING) {
            return Fail(ReadOutcome::Failed, GetLastError(), "write failed");
        }
        Waited waited = Finish(pipe.Get(), overlapped, stop, deadline, transferred, error);
        if (waited != Waited::Done) return FromWait(waited, error, "write");
        if (transferred != request.size()) return Fail(ReadOutcome::Failed, 0, "short write");

        std::string answer;
        std::array<char, 16 * 1024> buffer{};
        std::size_t line_end = std::string::npos;
        while (line_end == std::string::npos) {
            overlapped = {};
            overlapped.hEvent = event.Get();
            (void)ResetEvent(event.Get());
            transferred = 0;
            error = 0;
            if (!ReadFile(pipe.Get(), buffer.data(), static_cast<DWORD>(buffer.size()), nullptr,
                          &overlapped)) {
                const DWORD started = GetLastError();
                if (EndOfAnswer(started)) break;
                if (started != ERROR_IO_PENDING && started != ERROR_MORE_DATA) {
                    return Fail(ReadOutcome::Failed, started, "read failed");
                }
            }
            waited = Finish(pipe.Get(), overlapped, stop, deadline, transferred, error);
            if (waited == Waited::Failed && EndOfAnswer(error)) {
                break;
            }
            if (waited != Waited::Done) return FromWait(waited, error, "read");
            if (transferred == 0 && error != ERROR_MORE_DATA) break;
            const std::size_t searched = answer.size();
            answer.append(buffer.data(), transferred);
            line_end = answer.find('\n', searched);
            if (answer.size() > kMaxResponseBytes &&
                (line_end == std::string::npos || line_end > kMaxResponseBytes)) {
                return Fail(ReadOutcome::Malformed, 0, "answer too large");
            }
        }
        // A line not ended is not complete.
        if (line_end == std::string::npos) {
            return Fail(ReadOutcome::Malformed, 0, "the answer has no end of line");
        }
        std::string_view line(answer.data(), line_end);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        ParsedStatus parsed = ParseStatus(line);
        if (!parsed.status) return Fail(ReadOutcome::Malformed, 0, std::move(parsed.error));
        ReadResult result;
        result.outcome = ReadOutcome::Ok;
        result.status = std::move(parsed.status);
        return result;
    } catch (...) {
        return Fail(ReadOutcome::Failed, 0, "out of memory");
    }
}

bool Watcher::Start(Options options) noexcept {
    if (thread_.joinable()) return true;
    try {
        options_ = std::move(options);
    } catch (...) {
        return false;
    }
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (stop_ == nullptr || wake_ == nullptr) {
        Stop();
        return false;
    }
    try {
        thread_ = std::thread(&Watcher::Run, this);
    } catch (...) {
        Stop();
        return false;
    }
    return true;
}

void Watcher::Stop() noexcept {
    if (thread_.joinable()) {
        SetEvent(stop_);
        thread_.join();
    }
    if (stop_ != nullptr) CloseHandle(stop_);
    if (wake_ != nullptr) CloseHandle(wake_);
    stop_ = nullptr;
    wake_ = nullptr;
    try {
        Publish({});
    } catch (...) {
    }
}

void Watcher::Wake() noexcept {
    if (wake_ != nullptr) SetEvent(wake_);
}

std::optional<Reading> Watcher::TryRead() const {
    std::unique_lock lock(published_mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return std::nullopt;
    return published_;
}

void Watcher::Publish(Reading reading) {
    std::lock_guard lock(published_mutex_);
    published_ = std::move(reading);
}

void Watcher::Run() noexcept {
    (void)SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    try {
        std::uint64_t last_good_ms = 0;
        bool present = false;
        // The outcome last logged while absent, so a machine without
        // cmdkeeper says so once rather than every 5 s.
        std::optional<ReadOutcome> logged_absent;
        while (true) {
            const ReadResult result = ReadStatusOnce(options_, stop_);
            if (result.outcome == ReadOutcome::Stopped) break;
            const std::uint64_t now = GetTickCount64();
            if (result.outcome == ReadOutcome::Ok) {
                Reading reading;
                reading.present = true;
                reading.jobs = LiveJobs(*result.status);
                reading.read_unix_ms = UnixMs();
                if (!present) {
                    (void)logging::TryInfo(std::format(L"cmdkeeper read; jobs={} live={}",
                                                       result.status->jobs.size(),
                                                       reading.jobs.size()));
                }
                Publish(std::move(reading));
                last_good_ms = now;
                present = true;
                logged_absent.reset();
            } else if (!present || now - last_good_ms > kPresentForMs) {
                if (present || logged_absent != result.outcome) {
                    std::wstring reason;
                    for (const char c : result.reason)
                        reason.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
                    (void)logging::TryInfo(
                        std::format(L"cmdkeeper not read: {} error={} reason=\"{}\"",
                                    OutcomeName(result.outcome), result.error, reason));
                    logged_absent = result.outcome;
                }
                if (present) Publish({});
                present = false;
            }
            const HANDLE handles[2]{stop_, wake_};
            if (WaitForMultipleObjects(2, handles, FALSE, options_.interval_ms) == WAIT_OBJECT_0) {
                break;
            }
        }
    } catch (...) {
        try {
            Publish({});
        } catch (...) {
        }
        (void)logging::TryError(L"cmdkeeper watcher ended after an unexpected failure");
    }
    (void)SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
}

}  // namespace gtg::ckp
