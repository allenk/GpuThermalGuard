#include "mcp/driver_log.hpp"

#include <array>
#include <chrono>
#include <format>
#include <optional>
#include <utility>

#include "agent/json_out.hpp"
#include "drvevent/event_reader.hpp"
#include "peer/protocol.hpp"

namespace gtg::mcp {
namespace {

// A machine in trouble writes hundreds at a time, and the asker is waiting.
constexpr std::size_t kMostRead = 5'000;
constexpr ULONGLONG kLongestReadMs = 3'000;
constexpr std::size_t kTextBytes = 200;

// The driver's own words, in front of a model: cleaned as a name is.
std::string Clean(const std::wstring& text) {
    return peer::wire::EncodeUtf8(peer::CleanName(text), kTextBytes);
}

}  // namespace

DriverLog ReadDriverLog(const drvevent::WevtApi* api, const std::int64_t now_ms) {
    DriverLog log;
    if (api == nullptr) return log;
    drvevent::EventReader reader(*api);
    const std::wstring query = drvevent::DriverFilter(std::nullopt);
    const drvevent::EventHandle results(*api,
                                        api->query(nullptr, nullptr, query.c_str(),
                                                   EvtQueryChannelPath | EvtQueryReverseDirection));
    if (!reader.ready() || !results) return log;

    const std::int64_t oldest = now_ms - kDriverLogDays * 86'400'000LL;
    const ULONGLONG until = GetTickCount64() + kLongestReadMs;
    std::size_t read = 0;
    for (;;) {
        std::array<EVT_HANDLE, 16> events{};
        DWORD count = 0;
        if (!api->next(results.get(), static_cast<DWORD>(events.size()), events.data(),
                       drvevent::kQueryWaitMs, 0, &count)) {
            log.readable = GetLastError() == ERROR_NO_MORE_ITEMS;
            return log;
        }

        bool past = false;
        for (DWORD i = 0; i < count; ++i) {
            const drvevent::EventHandle owned(*api, events[i]);
            drvevent::Event event;
            if (past || !reader.Read(owned.get(), event)) continue;
            // Newest first, so the first one too old is the last one needed.
            past = event.unix_ms < oldest;
            const drvevent::Kind kind = drvevent::Classify(event);
            if (past || kind == drvevent::Kind::None) continue;

            ++(kind == drvevent::Kind::Reset ? log.resets : log.errors);
            if (log.entries.size() < kDriverLogEvents) {
                log.entries.push_back({event.unix_ms, kind, drvevent::IsAboutLastSession(event),
                                       Clean(event.provider), event.id, Clean(event.text)});
            }
        }
        read += count;
        if (past) break;
        if (read >= kMostRead || GetTickCount64() >= until) {
            log.cut = true;
            break;
        }
    }
    log.readable = true;
    return log;
}

std::string DriverLogJson(const DriverLog& log) {
    std::string out;
    agent::json::Object root(out);
    root.Bool("readable", log.readable);
    root.Integer("days", kDriverLogDays);
    if (!log.readable) {
        root.Text(
            "message",
            "The Windows System log did not answer, so driver errors and resets are unknown.");
        root.Close();
        return out;
    }

    root.Integer("errors", log.errors);
    root.Integer("resets", log.resets);
    root.Bool("older_ones_left_out", log.cut);
    root.Key("events").push_back('[');
    for (const DriverLog::Entry& entry : log.entries) {
        if (&entry != log.entries.data()) out.push_back(',');
        agent::json::Object event(out);
        const std::chrono::sys_time<std::chrono::milliseconds> at{
            std::chrono::milliseconds(entry.unix_ms)};
        event.Text("at", std::format("{:%FT%T}Z", at));
        event.Text("kind", entry.kind == drvevent::Kind::Reset ? "driver_reset" : "driver_error");
        event.Text("source", entry.provider);
        event.Integer("id", entry.id);
        event.Text("text", entry.text);
        if (entry.about_last_session) event.Bool("written_at_the_next_start", true);
        event.Close();
    }
    out.push_back(']');
    root.Close();
    return out;
}

}  // namespace gtg::mcp
