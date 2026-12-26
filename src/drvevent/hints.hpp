#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "drvevent/classify.hpp"
#include "drvevent/episode.hpp"

// From what the log holds to what a reader can go on: the same rules that raise
// an alert, applied to the past. No Windows calls, so a test can play any
// history through it.
namespace gtg::drvevent {

inline constexpr std::int64_t kHistoryMs = 7 * 86'400'000LL;
// Windows writes a crash down at its next start. It ends the trouble that came
// at most this long before; 3 to 28 minutes in the crashes on record.
inline constexpr std::int64_t kCrashJoinsMs = 3'600'000;
inline constexpr std::size_t kCopiedEvents = 20;

// The records an alert is about.
struct Records {
    Event main;                // the first reset, or the first error without one
    std::vector<Event> first;  // for copying: enough to see how it began

    void Add(const Event& event) {
        const bool better = Classify(main) != Kind::Reset && Classify(event) == Kind::Reset;
        if (first.empty() || better) main = event;

        if (first.size() < kCopiedEvents) {
            first.push_back(event);
        } else if (IsAboutLastSession(event)) {
            first.back() = event;
        }
    }
};

struct Episode {
    Kind kind{Kind::None};
    bool crashed{};
    std::int64_t first_ms{};
    std::int64_t last_ms{};
    unsigned int resets{};
    unsigned int errors{};
    std::uint64_t first_record{};
    std::uint64_t last_record{};
    Records records;
};

// Events in the log's order become episodes in the same order.
[[nodiscard]] inline std::vector<Episode> Group(const std::vector<Event>& events) {
    std::vector<Episode> episodes;
    for (const Event& event : events) {
        const Kind kind = Classify(event);
        if (kind == Kind::None) continue;
        const bool crash = IsAboutLastSession(event);

        const std::int64_t gap = episodes.empty() ? 0 : event.unix_ms - episodes.back().last_ms;
        const bool same = !episodes.empty() && !episodes.back().crashed &&
                          (crash ? gap >= 0 && gap <= kCrashJoinsMs
                                 : gap < kEpisodeQuietMs && gap > -kEpisodeQuietMs);
        if (!same) {
            episodes.emplace_back();
            episodes.back().first_ms = episodes.back().last_ms = event.unix_ms;
            episodes.back().first_record = event.record;
        }

        Episode& episode = episodes.back();
        episode.kind = std::max(episode.kind, kind);
        episode.last_record = event.record;
        episode.records.Add(event);
        if (crash) {
            episode.crashed = true;
        } else {
            episode.last_ms = event.unix_ms;
            ++(kind == Kind::Reset ? episode.resets : episode.errors);
        }
    }
    return episodes;
}

// Which time this is within the 7 days before it.
struct History {
    unsigned int nth{1};
    std::int64_t previous_ms{};  // when the one before began; 0 without one
};

// A reset is counted among resets, an error among everything.
[[nodiscard]] inline History CountBack(const std::vector<Episode>& episodes,
                                       const std::size_t which) {
    History history;
    const Episode& last = episodes[which];
    for (std::size_t i = which; i-- > 0;) {
        const Episode& before = episodes[i];
        if (last.kind == Kind::Reset && before.kind != Kind::Reset) continue;
        const std::int64_t ago = last.first_ms - before.first_ms;
        if (ago < 0 || ago > kHistoryMs) continue;
        if (history.previous_ms == 0) history.previous_ms = before.first_ms;
        ++history.nth;
    }
    return history;
}

// What an alert knows besides its counts. Everything after `looked` comes from
// the look-up; what that did not find stays empty and is not mentioned.
struct Facts {
    Records records;
    std::wstring program;  // in front as it happened: a file name, never a path

    bool looked{};
    bool unreadable{};  // the log could not be read
    std::optional<History> history;
    std::optional<unsigned int> hardware_errors;  // WHEA records around it
    std::int64_t next_start_ms{};                 // when Windows started after it
    std::wstring driver;
    std::wstring windows;
};

// An episode from the log as an alert shows it.
[[nodiscard]] inline AlertView ViewOf(const Episode& episode, const std::int64_t started_ms) {
    AlertView view;
    view.kind = episode.kind;
    view.last_session = episode.crashed || episode.last_ms < started_ms;
    view.first_ms = episode.first_ms;
    view.last_ms = episode.last_ms;
    view.resets = episode.resets;
    view.errors = episode.errors;
    view.from_log = true;
    view.crashed = episode.crashed;
    view.last_record = episode.last_record;
    return view;
}

// "nvlddmkm 153", as Event Viewer names it but shorter.
[[nodiscard]] inline std::wstring SourceOf(const Event& event) {
    constexpr std::wstring_view kPrefix = L"Microsoft-Windows-";
    const std::wstring_view name = event.provider;
    return std::format(L"{} {}", name.starts_with(kPrefix) ? name.substr(kPrefix.size()) : name,
                       event.id);
}

// The driver's own words on one line, without the device name in front of them.
[[nodiscard]] inline std::wstring WordsOf(const Event& event) {
    if (IsAboutLastSession(event)) return L"VIDEO_TDR_FAILURE (0x116)";
    std::wstring words = event.text;
    if (words.starts_with(L"\\Device\\")) {
        const std::size_t end = words.find(L' ');
        words.erase(0, end == std::wstring::npos ? words.size() : end + 1);
    }
    if (words.size() > 200) words.resize(200);

    for (wchar_t& c : words) {
        if (c < L' ') c = L' ';
    }
    return words;
}

// "621.47" from the version Windows keeps, "32.0.16.2147": the last five digits.
[[nodiscard]] inline std::wstring NvidiaVersion(const std::wstring& windows_version) {
    std::wstring digits;
    for (const wchar_t c : windows_version) {
        if (c >= L'0' && c <= L'9') digits.push_back(c);
    }
    if (digits.size() < 5) return {};
    digits.erase(0, digits.size() - 5);
    return digits.substr(0, 3) + L"." + digits.substr(3);
}

// Where Event Viewer should look for this alert: everything around it, and
// what Windows wrote as it started again, when that was the same day.
[[nodiscard]] inline std::pair<std::int64_t, std::int64_t> ViewerRange(const AlertView& view,
                                                                       const Facts& facts) {
    constexpr std::int64_t kMinute = 60'000;
    std::int64_t to = view.last_ms + 10 * kMinute;
    const std::int64_t start = facts.next_start_ms;
    if (start > view.last_ms && start - view.last_ms <= 24 * 60 * kMinute) {
        to = std::max(to, start + 5 * kMinute);
    }
    return {view.first_ms - 10 * kMinute, to};
}

}  // namespace gtg::drvevent
