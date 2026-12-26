#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <vector>

#include "localization/localization.hpp"
#include "peer/hosts_view.hpp"
#include "peer/link.hpp"
#include "peer/protocol.hpp"
#include "tray/osd_compact.hpp"
#include "tray/osd_details.hpp"
#ifdef GTG_FEATURE_UPDATE
#include "update/hosts_wire.hpp"
#endif

// The Host View: one paired host at a time, in the expanded window under the
// dashboard's header, with every paired host reachable. What it shows is built
// on the UI thread from the link's table; how a host reads is the sender's own
// conclusions -- protection, raised, stale -- plus only what this machine
// knows: whether the host is heard, and its clock.
namespace gtg::tray::host_view {

inline constexpr std::uint32_t kDayMs = 86'400'000;
#ifdef GTG_FEATURE_CKP
// A host's work is shown while its last Work datagram is at most this old. The
// sender repeats it every second, so a host that stops naming a job, or stops
// being heard, drops the line within this.
inline constexpr std::uint64_t kWorkShownForMs = 3'000;
#endif

// The local time of day of an event `now_ms - event_ms` ago, from the local
// time of day now.
[[nodiscard]] constexpr std::uint32_t ClockAt(const std::uint64_t event_ms,
                                              const std::uint64_t now_ms,
                                              const std::uint32_t clock_ms) noexcept {
    const std::uint64_t ago = now_ms > event_ms ? (now_ms - event_ms) % kDayMs : 0;
    return static_cast<std::uint32_t>((clock_ms % kDayMs + kDayMs - ago) % kDayMs);
}

// For each paired host: since when this GTG has heard it without a break --
// no silence longer than lost, no goodbye -- and the local times of its last
// state and goodbye. Each time is taken once, when the event is first seen,
// so a time on the page never moves while it is read.
class Sessions {
public:
    struct Entry {
        std::uint64_t peer{};
        std::optional<std::uint64_t> since_ms;   // the first state of the unbroken run
        std::optional<std::uint64_t> last_ms;    // the last state seen
        std::uint32_t last_clock_ms{};
        std::optional<std::uint64_t> goodbye_ms;
        std::uint32_t goodbye_clock_ms{};

        friend bool operator==(const Entry&, const Entry&) = default;
    };

    // On every table read. `now_ms` is the clock the link stamps arrivals
    // with; `clock_ms` the local time of day at that moment.
    void Observe(const peer::Table& table, const std::uint64_t now_ms,
                 const std::uint32_t clock_ms) {
        std::vector<Entry> next;
        next.reserve(table.hosts.size());
        for (const peer::HostRow& row : table.hosts) {
            Entry entry;
            entry.peer = row.peer;
            if (const Entry* known = Find(row.peer)) entry = *known;
            const peer::Heard& heard = row.heard;
            if (heard.state_ms && heard.state_ms != entry.last_ms) {
                const bool broken = !entry.last_ms || *heard.state_ms < *entry.last_ms ||
                                    *heard.state_ms - *entry.last_ms > peer::kLostAfterMs ||
                                    (heard.goodbye_ms && *heard.goodbye_ms >= *entry.last_ms);
                if (broken) entry.since_ms = heard.state_ms;
                entry.last_ms = heard.state_ms;
                entry.last_clock_ms = ClockAt(*heard.state_ms, now_ms, clock_ms);
            }
            if (heard.goodbye_ms && heard.goodbye_ms != entry.goodbye_ms) {
                entry.goodbye_ms = heard.goodbye_ms;
                entry.goodbye_clock_ms = ClockAt(*heard.goodbye_ms, now_ms, clock_ms);
            }
            next.push_back(entry);
        }
        entries_ = std::move(next);
    }

    [[nodiscard]] const Entry* Find(const std::uint64_t peer) const noexcept {
        for (const Entry& entry : entries_) {
            if (entry.peer == peer) return &entry;
        }
        return nullptr;
    }

private:
    std::vector<Entry> entries_;
};

// One paired host as its page reads it.
struct Host {
    std::uint64_t peer{};
    std::wstring name;
    peer::Presence presence{peer::Presence::NotHeard};
    std::uint64_t silent_s{};                    // since its last state
    std::optional<std::uint64_t> heard_for_s;    // the unbroken run, while present
    std::optional<std::uint32_t> last_clock_s;   // local time of day of its last state
    std::optional<std::uint32_t> goodbye_clock_s;
    std::optional<peer::Endpoint> endpoint;
    // The last state it sent, whatever its presence now: a lost host's page
    // shows what it read when it went quiet.
    std::optional<peer::HostState> state;
    bool issued{};
    std::optional<std::int64_t> clock_skew_ms;
    // Its update state, where the updater is built in: a newer release at its
    // source, and whether an update is under way.
    std::optional<std::array<std::uint8_t, 3>> source_newer;
    bool updating{};
#ifdef GTG_FEATURE_CKP
    // The supervised jobs it says load it, from a fresh Work datagram.
    std::vector<peer::WorkEntry> work;
#endif

    [[nodiscard]] bool Present() const noexcept {
        return presence == peer::Presence::Online || presence == peer::Presence::Dim;
    }

    friend bool operator==(const Host&, const Host&) = default;
};

// Every paired host, in the reader's order.
[[nodiscard]] inline std::vector<Host> MakeHosts(const peer::Table& table,
                                                 const std::uint64_t now_ms,
                                                 const Sessions& sessions) {
    std::vector<Host> hosts;
    hosts.reserve(table.hosts.size());
    for (const peer::HostRow& row : table.hosts) {
        Host host;
        host.peer = row.peer;
        host.name = row.name;
        host.presence = peer::PresenceAt(row.heard, now_ms);
        if (row.heard.state_ms && now_ms > *row.heard.state_ms) {
            host.silent_s = (now_ms - *row.heard.state_ms) / 1'000;
        }
        if (const Sessions::Entry* entry = sessions.Find(row.peer)) {
            if (host.Present() && entry->since_ms && now_ms >= *entry->since_ms) {
                host.heard_for_s = (now_ms - *entry->since_ms) / 1'000;
            }
            if (entry->last_ms) host.last_clock_s = entry->last_clock_ms / 1'000;
            if (entry->goodbye_ms) host.goodbye_clock_s = entry->goodbye_clock_ms / 1'000;
        }
        host.endpoint = row.endpoint;
        host.state = row.state;
        host.issued = row.issued;
        host.clock_skew_ms = row.clock_skew_ms;
#ifdef GTG_FEATURE_UPDATE
        if (row.update_status) {
            if (const auto status = update::hosts::ReadStatus(*row.update_status)) {
                if (status->source == update::hosts::SourceIs::Newer) {
                    host.source_newer = status->source_version;
                }
                switch (status->phase) {
                    case update::hosts::Phase::Staging:
                    case update::hosts::Phase::Waiting:
                    case update::hosts::Phase::HandingOff:
                    case update::hosts::Phase::Exiting:
                    case update::hosts::Phase::Settling:
                        host.updating = true;
                        break;
                    default:
                        break;
                }
            }
        }
#endif
#ifdef GTG_FEATURE_CKP
        if (row.work && now_ms >= row.work_ms && now_ms - row.work_ms <= kWorkShownForMs) {
            host.work = row.work->entries;
        }
#endif
        hosts.push_back(std::move(host));
    }
    return hosts;
}

// "42 秒", "12 分 05 秒", "26 小時 04 分": a span, never read as a time of day.
[[nodiscard]] inline std::wstring Duration(const std::uint64_t seconds) {
    const std::uint64_t hours = seconds / 3'600;
    const std::uint64_t minutes = seconds / 60 % 60;
    const std::uint64_t rest = seconds % 60;
    if (seconds < 60) return localization::Format(L"{} 秒", L"{} s", rest);
    if (hours == 0)
        return localization::Format(L"{} 分 {:02} 秒", L"{} min {:02} s", minutes, rest);
    return localization::Format(L"{} 小時 {:02} 分", L"{} h {:02} min", hours, minutes);
}

// "04:19:18" from seconds since local midnight.
[[nodiscard]] inline std::wstring ClockText(const std::uint32_t seconds) {
    return std::format(L"{:02}:{:02}:{:02}", seconds / 3'600 % 24, seconds / 60 % 60, seconds % 60);
}

[[nodiscard]] inline std::wstring EndpointText(const peer::Endpoint& endpoint) {
    return std::format(L"{}.{}.{}.{}:{}", endpoint.address[0], endpoint.address[1],
                       endpoint.address[2], endpoint.address[3], endpoint.port);
}

[[nodiscard]] inline std::wstring VersionText(const std::array<std::uint8_t, 3>& version) {
    return std::format(L"{}.{}.{}", version[0], version[1], version[2]);
}

enum class Verdict { Normal, Attention, Alert, Unknown };

struct Assessment {
    Verdict verdict{Verdict::Normal};
    std::wstring badge;
    std::vector<std::wstring> reasons;
};

namespace detail {

[[nodiscard]] constexpr int Rank(const Verdict verdict) noexcept {
    switch (verdict) {
        case Verdict::Alert:
            return 3;
        case Verdict::Attention:
            return 2;
        case Verdict::Unknown:
            return 1;
        case Verdict::Normal:
            break;
    }
    return 0;
}

[[nodiscard]] inline std::wstring RecordName(const peer::Record record) {
    switch (record) {
        case peer::Record::Temperature:
            return std::wstring(localization::Select(L"溫度", L"Temp"));
        case peer::Record::Power:
            return std::wstring(localization::Select(L"功率", L"Power"));
        case peer::Record::Vram:
            return L"VRAM";
        case peer::Record::Gpu:
            return L"GPU";
        case peer::Record::Cpu:
            return L"CPU";
        case peer::Record::Ram:
            return L"RAM";
        case peer::Record::Fps:
            return L"FPS";
        case peer::Record::Network:
            return std::wstring(localization::Select(L"網路", L"NET"));
    }
    return {};
}

[[nodiscard]] inline std::wstring Seconds(const std::int64_t ms) {
    const std::int64_t magnitude = ms < 0 ? -ms : ms;
    return std::to_wstring((magnitude + 500) / 1'000);
}

}  // namespace detail

// Whether a host's record reads as raised, on its bar and in its assessment.
// FPS never does: it no longer warns (owner, 2026-12-19), and a GTG from
// before that still sends an unsteady FPS raised, with its alarm flag.
[[nodiscard]] constexpr bool ShowsRaised(const peer::Record which,
                                         const peer::RecordState& record) noexcept {
    return record.raised && which != peer::Record::Fps;
}

#ifdef GTG_FEATURE_CKP
// The lines naming the supervised jobs that load a host: one per job, with the
// records its state shows raised -- only while the host is online, and only
// those records. A job whose records are none of them is not shown. They say
// who; the verdict says how bad, and is not changed by them.
[[nodiscard]] inline std::vector<std::wstring> WorkLines(const Host& host) {
    std::vector<std::wstring> lines;
    if (host.presence != peer::Presence::Online || !host.state) return lines;
    for (const peer::WorkEntry& entry : host.work) {
        std::wstring records;
        for (std::size_t i = 0; i < peer::kRecords; ++i) {
            const auto which = static_cast<peer::Record>(i);
            if ((entry.records & peer::WorkBit(which)) == 0) continue;
            if (!ShowsRaised(which, host.state->records[i])) continue;
            if (!records.empty()) records += localization::Select(L"、", L", ");
            records += detail::RecordName(which);
        }
        if (records.empty()) continue;
        lines.push_back(localization::Format(L"CKP：{} 高負載中（{}）", L"CKP: {} under load ({})",
                                             entry.title, records));
    }
    return lines;
}
#endif

// The rule. The sender's conclusions are taken as sent, but for FPS; nothing
// is recomputed from its levels.
[[nodiscard]] inline Assessment Assess(const Host& host) {
    using localization::Select;
    Assessment a;
    const auto line = [&](const std::wstring_view zh, const std::wstring_view en) {
        a.reasons.emplace_back(Select(zh, en));
    };
    switch (host.presence) {
        case peer::Presence::Lost:
            a.verdict = Verdict::Alert;
            a.badge = Select(L"警示", L"Alert");
            line(L"失聯：沒有告別就消失，保護狀態無法確認",
                 L"Lost: gone without a goodbye; protection unconfirmed");
            line(L"可能是當機、TDR、斷電或斷網", L"A crash, a TDR, a power cut or the network");
            return a;
        case peer::Presence::Offline:
            a.verdict = Verdict::Unknown;
            a.badge = Select(L"離線", L"Offline");
            line(L"對方已告別：正常結束、登出或睡眠", L"It said goodbye: exit, sign-out or sleep");
            return a;
        case peer::Presence::NotHeard:
            a.verdict = Verdict::Unknown;
            a.badge = Select(L"無法評估", L"No word yet");
            line(L"這次啟動後還沒收到它的狀態", L"Nothing heard from it since this GTG started");
            if (host.clock_skew_ms) {
                a.reasons.push_back(localization::Format(L"時鐘差 {} 秒，連線被拒",
                                                         L"Refused: clocks {} s apart",
                                                         detail::Seconds(*host.clock_skew_ms)));
            }
            if (host.issued) {
                line(L"這台發的配對碼：若一直收不到，檢查這台的防火牆",
                     L"This GTG issued the code: if nothing arrives, check its firewall");
            }
            return a;
        case peer::Presence::Online:
        case peer::Presence::Dim:
            break;
    }
    const auto raise = [&](const Verdict verdict) {
        if (detail::Rank(verdict) > detail::Rank(a.verdict)) a.verdict = verdict;
    };
    const peer::HostState* state = host.state ? &*host.state : nullptr;
    if (state != nullptr) {
        switch (state->protection) {
            case peer::Protection::Fault:
                raise(Verdict::Alert);
                line(L"保護故障：寫入沒有驗證成功，或失去 GPU",
                     L"Protection fault: a write did not verify, or the GPU was lost");
                break;
            case peer::Protection::SafePower:
                raise(Verdict::Attention);
                line(L"安全功率中：保護已介入", L"Held at safe power: protection stepped in");
                break;
            case peer::Protection::Warning:
                raise(Verdict::Attention);
                line(L"接近觸發溫度", L"Near the trigger temperature");
                break;
            case peer::Protection::Unknown:
                raise(Verdict::Unknown);
                line(L"沒有保護在跑：沒有 NVIDIA GPU，只監看",
                     L"No protection running: no NVIDIA GPU, monitoring only");
                break;
            case peer::Protection::Normal:
                break;
        }
        std::wstring raised;
        for (std::size_t i = 0; i < peer::kRecords; ++i) {
            const peer::RecordState& record = state->records[i];
            const auto which = static_cast<peer::Record>(i);
            if (!ShowsRaised(which, record)) continue;
            // The protection line already says it.
            if (which == peer::Record::Temperature &&
                state->protection != peer::Protection::Normal) {
                continue;
            }
            if (!raised.empty()) raised += Select(L"、", L", ");
            raised += detail::RecordName(which);
            const bool percent = which == peer::Record::Vram || which == peer::Record::Gpu ||
                                 which == peer::Record::Cpu || which == peer::Record::Ram;
            if (percent && record.value) raised += std::format(L" {:.0f}%", *record.value);
        }
        if (!raised.empty()) {
            raise(Verdict::Attention);
            a.reasons.push_back(
                localization::Format(L"{} 持續高負載", L"{} under sustained load", raised));
        }
#ifdef GTG_FEATURE_CKP
        for (std::wstring& work : WorkLines(host))
            a.reasons.push_back(std::move(work));
#endif
        if (state->stale) {
            raise(Verdict::Attention);
            line(L"對方的遙測過舊", L"Its telemetry is old");
        }
    }
    if (host.presence == peer::Presence::Dim) {
        raise(Verdict::Attention);
        a.reasons.push_back(
            localization::Format(L"延遲：{} 秒沒有收到", L"Late: nothing for {} s", host.silent_s));
    }
    if (host.clock_skew_ms) {
        raise(Verdict::Attention);
        a.reasons.push_back(localization::Format(L"時鐘差 {} 秒", L"Clocks {} s apart",
                                                 detail::Seconds(*host.clock_skew_ms)));
    }
    switch (a.verdict) {
        case Verdict::Normal:
            a.badge = Select(L"正常", L"Normal");
            line(L"保護待命，沒有持續高負載", L"Protection armed, no sustained load");
            break;
        case Verdict::Attention:
            a.badge = Select(L"注意", L"Attention");
            break;
        case Verdict::Alert:
            a.badge = Select(L"警示", L"Alert");
            break;
        case Verdict::Unknown:
            a.badge = Select(L"只監看", L"Monitoring only");
            break;
    }
    return a;
}

// Where the view opens when the record was not pressed on a host: the first
// host in alert, or the first paired host.
[[nodiscard]] inline std::optional<std::uint64_t> OpeningPeer(const std::vector<Host>& hosts) {
    for (const Host& host : hosts) {
        if (Assess(host).verdict == Verdict::Alert) return host.peer;
    }
    if (hosts.empty()) return std::nullopt;
    return hosts.front().peer;
}

// The page's place in the list: its host's, or the first while that host is
// no longer paired.
[[nodiscard]] inline std::size_t IndexOf(const std::vector<Host>& hosts,
                                         const std::uint64_t peer) noexcept {
    for (std::size_t i = 0; i < hosts.size(); ++i) {
        if (hosts[i].peer == peer) return i;
    }
    return 0;
}

// The pager wraps at both ends.
[[nodiscard]] constexpr std::size_t Step(const std::size_t current, const std::size_t count,
                                         const bool forward) noexcept {
    if (count == 0) return 0;
    const std::size_t at = current % count;
    return forward ? (at + 1) % count : (at + count - 1) % count;
}

struct Box {
    float x{};
    float y{};
    float width{};
    float height{};

    [[nodiscard]] constexpr bool Contains(const float px, const float py) const noexcept {
        return px >= x && px < x + width && py >= y && py < y + height;
    }

    friend constexpr bool operator==(const Box&, const Box&) = default;
};

inline constexpr float kPagerWidthDip = 76.0F;
inline constexpr float kChipMaxDip = 34.0F;
inline constexpr float kChipGapDip = 4.0F;
inline constexpr float kChipHeightDip = 7.0F;
// A chip is pressed anywhere in its column of the strip's band, which is
// taller than the chip: 5 dip is too small to aim at.
inline constexpr float kStripBandDip = 13.0F;

// The page's title and strip, in dip.
struct Geometry {
    Box back;
    Box pager;
    Box title;   // the verdict mark and the name, between back and the pager
    Box strip;   // the band the chips are drawn in and pressed in
    float chip_width{};
    std::size_t chips{};
    float body_top{};   // where the link section begins
    float left{};
    float right{};
    float bottom{};
};

[[nodiscard]] constexpr Geometry MakeGeometry(const float width, const float height,
                                              const std::size_t hosts) noexcept {
    Geometry g;
    g.left = details::kMarginDip;
    g.right = width - details::kMarginDip;
    g.bottom = height - details::kMarginDip;
    const float control_y =
        details::kTopDip + (details::kTitleHeightDip - details::kControlDip) / 2.0F;
    g.back = {g.left, control_y, details::kControlDip, details::kControlDip};
    g.pager = {g.right - kPagerWidthDip, control_y, kPagerWidthDip, details::kControlDip};
    const float title_x = g.back.x + g.back.width + 8.0F;
    g.title = {title_x, details::kTopDip, std::max(0.0F, g.pager.x - 8.0F - title_x),
               details::kTitleHeightDip};
    g.chips = hosts;
    const float strip_y = details::kTopDip + details::kTitleHeightDip + 2.0F;
    g.strip = {g.left, strip_y, g.right - g.left, kStripBandDip};
    if (hosts > 0) {
        const float count = static_cast<float>(hosts);
        g.chip_width =
            std::min(kChipMaxDip, (g.strip.width - kChipGapDip * (count - 1.0F)) / count);
    }
    g.body_top = strip_y + kStripBandDip + 4.0F;
    return g;
}

// Chip `i`, as drawn: centred in the band, the current one taller.
[[nodiscard]] constexpr Box ChipAt(const Geometry& g, const std::size_t i,
                                   const bool current) noexcept {
    const float height = current ? kChipHeightDip : 5.0F;
    return {g.left + static_cast<float>(i) * (g.chip_width + kChipGapDip),
            g.strip.y + (g.strip.height - height) / 2.0F, g.chip_width, height};
}

enum class Target { None, Back, Previous, Next, Chip };

struct Hit {
    Target target{Target::None};
    std::size_t chip{};

    friend constexpr bool operator==(const Hit&, const Hit&) = default;
};

[[nodiscard]] constexpr Hit HitTest(const Geometry& g, const float x, const float y) noexcept {
    if (g.back.Contains(x, y)) return {Target::Back, 0};
    if (g.pager.Contains(x, y)) {
        return {x < g.pager.x + g.pager.width / 2.0F ? Target::Previous : Target::Next, 0};
    }
    if (g.chips > 0 && g.strip.Contains(x, y)) {
        // Each chip owns its column and half of the gap on either side.
        const float pitch = g.chip_width + kChipGapDip;
        const float offset = x - g.left + kChipGapDip / 2.0F;
        if (offset >= 0.0F && pitch > 0.0F) {
            const auto index = static_cast<std::size_t>(offset / pitch);
            if (index < g.chips) return {Target::Chip, index};
        }
    }
    return {};
}

// Where each of `shown` hosts sits on the Hosts record, in the unit `area` is
// given in, `unit` being one dip in it. Drawing and the double-click both
// read these, so a press lands on the host drawn under it.

// The compact cell, under its label: one host fills it, two share it side by
// side, three or four take a quarter each.
[[nodiscard]] constexpr Box CellPlace(const Box& cell, const std::size_t shown, const std::size_t i,
                                      const float unit) noexcept {
    const Box content{cell.x + 3.0F * unit, cell.y + 15.0F * unit, cell.width - 6.0F * unit,
                      cell.height - 18.0F * unit};
    const float gap = 3.0F * unit;
    if (shown <= 1) return content;
    const float width = (content.width - gap) / 2.0F;
    if (shown == 2) {
        return {content.x + static_cast<float>(i) * (width + gap), content.y, width,
                content.height};
    }
    const float height = (content.height - gap) / 2.0F;
    return {content.x + static_cast<float>(i % 2) * (width + gap),
            content.y + static_cast<float>(i / 2) * (height + gap), width, height};
}

// The lane: four fixed places across the curves' span.
[[nodiscard]] constexpr Box LanePlace(const Box& row, const std::size_t i,
                                      const float unit) noexcept {
    const auto span = compact::LaneGraphSpan(row.x, row.width, compact::LaneScale(row.height));
    const float gap = 4.0F * unit;
    const float width = (span.width - gap * 3.0F) / 4.0F;
    return {span.x + static_cast<float>(i) * (width + gap), row.y + 2.0F * unit, width,
            row.height - 4.0F * unit};
}

// The card, under its label: one host, two side by side, three or four in a
// 2 x 2 grid, and four across when the card spans both columns.
[[nodiscard]] constexpr Box CardPlace(const Box& card, const bool wide, const std::size_t shown,
                                      const std::size_t i, const float unit) noexcept {
    const Box content{card.x + 4.0F * unit, card.y + 21.0F * unit, card.width - 8.0F * unit,
                      card.height - 25.0F * unit};
    const float gap = 4.0F * unit;
    if (wide) {
        const float width = (content.width - gap * 3.0F) / 4.0F;
        return {content.x + static_cast<float>(i) * (width + gap), content.y, width,
                content.height};
    }
    if (shown <= 1) return content;
    const float width = (content.width - gap) / 2.0F;
    if (shown == 2) {
        return {content.x + static_cast<float>(i) * (width + gap), content.y, width,
                content.height};
    }
    const float height = (content.height - gap) / 2.0F;
    return {content.x + static_cast<float>(i % 2) * (width + gap),
            content.y + static_cast<float>(i / 2) * (height + gap), width, height};
}

// The shown host whose place holds the point, if any.
template <typename Place>
[[nodiscard]] constexpr std::optional<std::size_t> PlaceAt(const std::size_t shown, const float x,
                                                           const float y, Place place) {
    for (std::size_t i = 0; i < shown && i < peer::kShownHosts; ++i) {
        if (place(i).Contains(x, y)) return i;
    }
    return std::nullopt;
}

}  // namespace gtg::tray::host_view
