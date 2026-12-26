#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "mcp/tools.hpp"

// One client's conversation over stdio: a JSON-RPC message a line in, a message
// a line out.
//
// Two generations of the protocol are spoken. From 2026-07-28 on there is no
// handshake: every request says in its `_meta` which version it speaks, and is
// answered on its own. Before that a client opens with `initialize`. Which one
// a request belongs to is seen from the request itself.
namespace gtg::mcp {

inline constexpr std::string_view kModernProtocol = "2026-07-28";
inline constexpr std::string_view kNewestOldProtocol = "2025-11-25";

inline constexpr std::size_t kLongestLine = 1024 * 1024;

class Session {
public:
    // `write` gets one whole message, without its line end, and is never called
    // by two threads at once.
    Session(const Tools& tools, std::string version, std::function<void(std::string_view)> write);

    // Stops what runs and waits for it.
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // One line. A tool runs on a thread of its own, so a long measurement does
    // not keep the next line waiting.
    void Handle(std::string_view line);
    // A line longer than kLongestLine came and was thrown away.
    void HandleOverlong();

    // The client has gone: stops what runs and waits at most this long. False
    // when something still runs, and then only ending the process ends it.
    bool Finish(std::chrono::milliseconds longest);

private:
    struct Call {
        std::string id;
        bool done{};
        std::jthread thread;
    };

    struct Incoming;

    void HandleRequest(const Incoming& request);
    void Initialize(const Incoming& request);
    void Discover(const Incoming& request);
    void ListTools(const Incoming& request);
    void CallTool(const Incoming& request);
    void Cancel(const update::json::Value* params);

    void Reply(std::string_view id, std::string_view result);
    void Fail(std::string_view id, int code, std::string_view message, std::string_view data = {});
    void Write(const std::string& message);
    void Reap();

    const Tools& tools_;
    const std::string version_;
    const std::function<void(std::string_view)> write_;
    bool initialized_{};

    std::mutex writing_;
    std::mutex mutex_;
    std::condition_variable idle_;
    std::list<Call> calls_;
};

}  // namespace gtg::mcp
