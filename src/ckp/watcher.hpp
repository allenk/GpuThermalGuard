#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "ckp/status.hpp"

// cmdkeeper's live jobs, read on a thread of GTG's own.
//
// The thread exists only while the Tray asks for it (while the top-app sampler
// runs), in background mode. It reads cmdkeeper's `status` once every 5 s and
// at once when asked (Details opening), and publishes the live jobs behind a
// mutex; the UI takes them with a try-lock and never waits. One read is one
// connection to cmdkeeper's local pipe with a 1 s deadline; every wait also
// listens to the stop event, so Stop returns as soon as the thread sees it.
//
// It holds no NVML session and shares no lock, queue or handle with
// protection, the sampler, the peer link, the Service or IPC. It sends
// cmdkeeper nothing but the status request and acts on nothing it reads. A
// machine without cmdkeeper, or a cmdkeeper that is slow, refused or answering
// nonsense, reads as absent and nothing is shown.
namespace gtg::ckp {

inline constexpr std::uint32_t kReadIntervalMs = 5'000;
inline constexpr std::uint32_t kReadDeadlineMs = 1'000;
// cmdkeeper counts as absent once nothing good has been read for this long, so
// one busy or failed read does not blank the view.
inline constexpr std::uint64_t kPresentForMs = 15'000;

struct Options {
    // Empty: cmdkeeper's per-user pipe for this user (PipeNameFor, USERNAME).
    std::wstring pipe;
    // The file name the pipe's server must run, compared without case; empty
    // checks nothing. A weak check against an accidental squatter, not a
    // security boundary: the identification-only connection is that.
    std::wstring server_image{L"cmdkeeper.exe"};
    std::uint32_t interval_ms{kReadIntervalMs};
    std::uint32_t deadline_ms{kReadDeadlineMs};
};

enum class ReadOutcome : std::uint8_t {
    Ok,
    Absent,      // no such pipe: cmdkeeper is not running here
    Busy,        // every instance of the pipe is serving another client
    Refused,     // the server is not the program it must be
    Failed,      // a connection, write or read failed, or the deadline passed
    Malformed,   // an answer that is too large or not a status
    Stopped,     // the stop event came first
};

struct ReadResult {
    ReadOutcome outcome{ReadOutcome::Failed};
    std::optional<Status> status;
    // The Win32 error or the parser's reason, for the journal.
    unsigned long error{};
    std::string reason;
};

// One status read: connect, check the server, write the request, read one
// line, parse it. `stop` is an event handle the waits also listen to; null
// for none. Identification-level security on the connection: the server can
// tell who GTG is and cannot act as it.
[[nodiscard]] ReadResult ReadStatusOnce(const Options& options, void* stop) noexcept;

// What the UI reads.
struct Reading {
    // cmdkeeper answered within kPresentForMs.
    bool present{};
    std::vector<Job> jobs;   // the live ones, in cmdkeeper's order
    // When the jobs were read, Unix milliseconds: an uptime is measured to it.
    std::int64_t read_unix_ms{};

    [[nodiscard]] bool operator==(const Reading&) const = default;
};

class Watcher {
public:
    Watcher() = default;

    ~Watcher() { Stop(); }

    Watcher(const Watcher&) = delete;
    Watcher& operator=(const Watcher&) = delete;

    // Creates the thread, which reads at once. False if it could not be
    // created.
    [[nodiscard]] bool Start(Options options = {}) noexcept;
    // Signals the thread and joins it. A read in progress is abandoned at its
    // next wait.
    void Stop() noexcept;

    [[nodiscard]] bool Running() const noexcept { return thread_.joinable(); }

    // Reads now rather than at the next interval.
    void Wake() noexcept;

    // The last published reading, or nothing if it is being published at
    // this instant. Never waits.
    [[nodiscard]] std::optional<Reading> TryRead() const;

private:
    void Run() noexcept;
    void Publish(Reading reading);

    Options options_;
    std::thread thread_;
    void* stop_{};   // manual-reset event
    void* wake_{};   // auto-reset event
    mutable std::mutex published_mutex_;
    Reading published_;
};

}  // namespace gtg::ckp
