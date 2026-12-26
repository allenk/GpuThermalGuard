#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "drvevent/watcher.hpp"

// What the Windows System log holds about the GPU driver, for an agent that
// asks what happened. Read when asked, by this program: GTG spends nothing.
namespace gtg::mcp {

inline constexpr int kDriverLogDays = 7;
inline constexpr std::size_t kDriverLogEvents = 50;

struct DriverLog {
    struct Entry {
        std::int64_t unix_ms{};
        drvevent::Kind kind{drvevent::Kind::Error};
        // Written at the next start, about the session that ended.
        bool about_last_session{};
        std::string provider;
        unsigned int id{};
        std::string text;
    };

    // False when the log did not answer; then nothing is known, which is not
    // the same as nothing having happened.
    bool readable{};
    // The log holds more than was read.
    bool cut{};
    unsigned int errors{};
    unsigned int resets{};
    // Newest first, at most kDriverLogEvents of those counted.
    std::vector<Entry> entries;
};

// `api` may be null: a Windows without the Event Log functions.
[[nodiscard]] DriverLog ReadDriverLog(const drvevent::WevtApi* api, std::int64_t now_ms);

[[nodiscard]] std::string DriverLogJson(const DriverLog& log);

}  // namespace gtg::mcp
