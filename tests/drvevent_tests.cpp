// Tests of the driver-event listener: what counts as a reset, how events become
// one alert and an alert says what to do, the listener and the look-up against a
// log of the test's own, the alert window, and the supervisor passing a reset
// on to its Tray.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/protection.hpp"
#include "core/restore_policy.hpp"
#include "core/working_limit.hpp"
#include "drvevent/alert_window.hpp"
#include "drvevent/classify.hpp"
#include "drvevent/episode.hpp"
#include "drvevent/hints.hpp"
#include "drvevent/lookup.hpp"
#include "drvevent/monitor.hpp"
#include "drvevent/viewer_command.hpp"
#include "drvevent/watcher.hpp"
#include "fake_event_log.hpp"
#include "supervision/supervisor.hpp"

namespace {

using namespace gtg::drvevent;
using gtg::ProtectionAction;
using gtg::ProtectionState;
using gtg::localization::UiLanguage;
using gtg::supervision::SafePower;

void Require(const bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

bool WaitFor(const std::function<bool()>& condition, const int ms = 5'000) {
    const ULONGLONG until = GetTickCount64() + static_cast<ULONGLONG>(ms);
    while (GetTickCount64() < until) {
        if (condition()) return true;
        Sleep(5);
    }
    return condition();
}

// --- Rules ------------------------------------------------------------------

void TestDriverEventClassify() {
    int number = 0;
    for (const auto& sample : fake_log::kSamples) {
        const Event event{1,
                          0,
                          L"nvlddmkm",
                          sample.id,
                          L"\\Device\\Video3 " + std::wstring(sample.text),
                          std::nullopt};
        Require(Classify(event) == (sample.reset ? Kind::Reset : Kind::Error),
                "recorded event " + std::to_string(number) + " must classify as recorded");
        ++number;
    }

    const auto driver = [](const unsigned int id, const wchar_t* text) {
        return Classify({1, 0, L"nvlddmkm", id, text, std::nullopt});
    };
    Require(driver(153, L"gpurcreset tdr  OCCURRED on gpuid: 100") == Kind::Reset,
            "case and spacing do not matter");
    Require(driver(14, L"CMDre 00000001") == Kind::Error, "14 is an error");
    Require(driver(13, L"TDR occurred") == Kind::Error, "only 153 reports a reset");
    Require(driver(1, L"TDR occurred") == Kind::None, "any other number says nothing");

    const auto power = [](const std::uint64_t code) {
        return Classify({1, 0, L"Microsoft-Windows-Kernel-Power", 41, L"", code});
    };
    Require(power(0x116) == Kind::Reset, "a stop with VIDEO_TDR_FAILURE is a reset");
    Require(power(0x133) == Kind::None, "0x133 is a DPC watchdog, here a Bluetooth driver");
    Require(power(0x9F) == Kind::None, "0x9F is a power state failure");
    Require(power(0) == Kind::None, "a plain power loss says nothing about the GPU");
    Require(
        Classify({1, 0, L"Microsoft-Windows-Kernel-Power", 41, L"", std::nullopt}) == Kind::None,
        "a stop with no code says nothing");
    Require(Classify({1, 0, L"Display", 4101, L"", std::nullopt}) == Kind::Reset,
            "Windows' own report of a recovered display driver");
    Require(Classify({1, 0, L"BTHUSB", 153, L"TDR occurred", std::nullopt}) == Kind::None,
            "another driver's words are not the GPU's");
}

void TestDriverEpisodes() {
    AlertModel model;
    auto step = model.Observe({Kind::Error, 1'000, false});
    Require(step.raise && !step.ask_safe_power,
            "the first error alerts and leaves the limit alone");
    step = model.Observe({Kind::Error, 1'004, false});
    Require(!step.raise && step.update, "more of the same only counts");
    step = model.Observe({Kind::Reset, 5'000, false});
    Require(step.raise && step.ask_safe_power, "an error that becomes a reset alerts again");
    Require(model.view().resets == 1 && model.view().errors == 2 &&
                model.view().first_ms == 1'000 && model.view().last_ms == 5'000,
            "the alert counts from the first report nobody dismissed");
    step = model.Observe({Kind::Reset, 5'119, false});
    Require(!step.raise && !step.ask_safe_power, "a burst asks for safe power once");
    step = model.Observe({Kind::Reset, 7'119, false});
    Require(!step.raise && step.ask_safe_power, "a reset 2 s on may have cost the limit again");

    model.Dismiss();
    step = model.Observe({Kind::Reset, 20'000, false});
    Require(!step.raise && !step.update, "dismissed, the same episode stays quiet");
    step = model.Observe({Kind::Error, 80'000, false});
    Require(step.raise && model.view().kind == Kind::Error && model.view().resets == 0 &&
                model.view().first_ms == 80'000,
            "60 s of quiet later it is a new episode, counted from its own start");

    // An undismissed alert carries on into the next episode.
    step = model.Observe({Kind::Error, 200'000, false});
    Require(step.raise && model.view().errors == 2 && model.view().first_ms == 80'000,
            "a new episode under an open alert raises it and keeps the first time");
    // A clock set back must not silence what follows.
    step = model.Observe({Kind::Error, 200'000 - 3'600'000, false});
    Require(step.raise, "an hour earlier on the clock is not the same minute");

    // The session before the restart, then this one.
    AlertModel restarted;
    (void)restarted.Observe({Kind::Reset, 1'000, true});
    step = restarted.Observe({Kind::Error, 2'000, false});
    Require(step.raise && restarted.view().kind == Kind::Error && !restarted.view().last_session &&
                restarted.view().resets == 0,
            "something new in this session is not mixed with the last one");

    // What the log holds of the last session, and the crash that ended it.
    AlertView found{Kind::Reset, false, 1'000, 9'000, 3, 1};
    found.last_session = true;
    found.last_record = 7;
    AlertModel review;
    (void)review.SetSafePower(SafePower::Verified, 250);
    step = review.ShowFromLog(found);
    Require(step.raise && review.view().from_log && review.view().resets == 3 &&
                review.view().safe_power == SafePower::Verified,
            "a reset from the log is shown with what the power limit is now");
    const Report crash{
        .kind = Kind::Reset, .unix_ms = 900'000, .last_session = true, .crash = true, .record = 9};
    step = review.Observe(crash);
    Require(!step.raise && step.update && step.ask_safe_power && review.view().crashed &&
                review.view().resets == 3 && review.view().last_ms == 9'000,
            "the crash that ended it joins it: no second alert, but safe power is asked for");
    step = review.Observe({Kind::Reset, 1'000'000, false});
    Require(step.raise && step.begins && !review.view().from_log && review.view().resets == 1,
            "a reset now is an alert of its own");
    Require(!review.ShowFromLog(found).raise && review.view().resets == 1,
            "and the log does not talk over it");

    // Asked for while the same trouble goes on.
    review.Dismiss();
    AlertView now{Kind::Reset, false, 1'000'000, 1'000'000, 1, 0};
    now.last_record = 10;
    (void)review.ShowFromLog(now);
    (void)review.Observe({.kind = Kind::Reset, .unix_ms = 1'000'000, .record = 10});
    Require(review.view().resets == 1, "a record the log already gave is not counted again");
    step = review.Observe({.kind = Kind::Reset, .unix_ms = 1'000'100, .record = 11});
    Require(!step.raise && review.view().resets == 2, "the next one is");
    review.Dismiss();
    Require(review.ShowFromLog({}).raise, "the log may have nothing to show");
    step = review.Observe({.kind = Kind::Reset, .unix_ms = 1'000'200, .record = 12});
    Require(step.raise && step.begins && review.view().first_ms == 1'000'200,
            "and whatever comes then is an alert of its own");

    AlertModel crashed;
    step = crashed.Observe(crash);
    Require(step.raise && crashed.view().crashed && crashed.view().resets == 0,
            "the crash record alone raises it");
    found.last_record = 9;
    found.crashed = true;
    step = crashed.ShowFromLog(found);
    Require(!step.raise && step.update && crashed.view().resets == 3,
            "and the log then completes it without raising it again");

    AlertModel power;
    Require(!power.SetSafePower(SafePower::Verified, 250), "nothing is up, nothing to update");
    (void)power.Observe({Kind::Reset, 1'000, false});
    Require(power.view().safe_power == SafePower::Pending, "a new reset is not protected yet");
    Require(power.SetSafePower(SafePower::Verified, 250), "the alert says it once verified");
    Require(!power.SetSafePower(SafePower::Verified, 250), "and is not redrawn for the same");
    (void)power.Observe({Kind::Reset, 4'000, false});
    Require(power.view().safe_power == SafePower::Pending,
            "another reset may have undone it: not verified until read back again");
}

// The driver events of 2026-12-10 to 12-25 on the machine the alert first met:
// day, time, and how many of each. Times count from the first day's midnight.
constexpr std::int64_t kMinute = 60'000;

constexpr std::int64_t At(const int day, const int hour, const int minute) {
    return (day * 1'440LL + hour * 60 + minute) * kMinute + 1'000'000'000'000LL;
}

std::vector<Event> RecordedDays() {
    std::vector<Event> events;
    const auto burst = [&](std::int64_t at, const int errors, const int resets) {
        for (int i = 0; i < errors + resets; ++i, at += 10) {
            events.push_back({events.size() + 1, at, L"nvlddmkm", i < errors ? 14U : 153U,
                              i < errors ? L"\\Device\\Video3 CMDre 00000001"
                                         : L"\\Device\\Video3 GpuRcReset TDR occurred on GPUID:100",
                              std::nullopt});
        }
    };
    burst(At(0, 14, 50), 44, 1);
    burst(At(0, 15, 44), 44, 1);
    burst(At(0, 16, 21), 43, 506);
    burst(At(0, 16, 57), 1, 0);
    events.push_back({events.size() + 1, At(0, 17, 16), L"Microsoft-Windows-Kernel-Power", 41, L"",
                      kVideoTdrFailure});
    burst(At(0, 18, 4), 44, 1);
    burst(At(4, 19, 54), 17, 0);
    burst(At(4, 20, 15), 34, 0);
    burst(At(5, 1, 58), 17, 0);
    burst(At(5, 9, 48), 17, 0);
    burst(At(14, 12, 3), 447, 0);
    events.push_back(
        {events.size() + 1, At(14, 12, 20), L"Microsoft-Windows-Kernel-Power", 41, L"", 0x133});
    burst(At(14, 12, 28), 447, 0);
    burst(At(15, 13, 46), 1, 0);
    return events;
}

void TestDriverHistory() {
    const std::vector<Event> events = RecordedDays();
    const std::vector<Episode> episodes = Group(events);
    Require(episodes.size() == 12, "the recorded days hold 12 episodes");
    Require(episodes[0].kind == Kind::Reset && episodes[0].resets == 1 && episodes[0].errors == 44,
            "errors and the reset they lead to are one");
    Require(episodes[0].records.main.id == 153 && episodes[0].records.first.size() == 20,
            "the reset is what it is about, and 20 records are enough to copy");
    Require(episodes[3].crashed && episodes[3].kind == Kind::Reset && episodes[3].resets == 0 &&
                episodes[3].errors == 1 && episodes[3].last_ms == At(0, 16, 57) &&
                episodes[3].records.first.size() == 2,
            "one error, and the crash 19 minutes later that it led to");
    Require(!episodes[9].crashed && !episodes[10].crashed, "a 0x133 is not the driver's crash");

    const auto back = [&](const std::size_t which) {
        return CountBack(episodes, which);
    };
    Require(back(11).nth == 3 && back(11).previous_ms == At(14, 12, 28),
            "the error of the 25th is the third in 7 days, though the others were a day before");
    Require(back(9).nth == 1 && back(9).previous_ms == 0, "10 days of quiet make it the first");
    Require(back(4).nth == 5 && back(4).previous_ms == At(0, 16, 57),
            "a reset counts the resets before it, a crash among them");
    Require(back(5).nth == 6, "an error counts whatever came before");

    std::vector<Event> later = events;
    later.push_back({99, At(15, 14, 0), L"nvlddmkm", 153, L"TDR occurred", std::nullopt});
    Require(CountBack(Group(later), 12).nth == 1, "but a reset does not count the errors");

    std::vector<Event> crashes{events[0]};
    crashes[0].unix_ms = 0;
    const auto crash = [&](const std::int64_t at) {
        crashes.push_back({9, at, L"Microsoft-Windows-Kernel-Power", 41, L"", kVideoTdrFailure});
    };
    crash(kCrashJoinsMs + 1);
    crash(kCrashJoinsMs + 2);
    Require(Group(crashes).size() == 3, "a crash long after, or after another crash, is its own");
    crashes.assign(30, events[0]);
    crash(events[0].unix_ms + 1);
    Require(Group(crashes)[0].records.first.size() == 20 &&
                Group(crashes)[0].records.first.back().id == 41,
            "the crash is always among the records copied");

    Require(WordsOf(events[0]) == L"CMDre 00000001" && SourceOf(events[0]) == L"nvlddmkm 14",
            "the driver's words, without the device in front");
    Require(SourceOf(crashes.back()) == L"Kernel-Power 41" &&
                WordsOf(crashes.back()) == L"VIDEO_TDR_FAILURE (0x116)",
            "a crash record has a number, not words");
    Require(NvidiaVersion(L"32.0.16.2147") == L"621.47" &&
                NvidiaVersion(L"32.0.15.606") == L"156.06" && NvidiaVersion(L"").empty(),
            "the driver version as its maker writes it");
}

void TestDriverViewerCommand() {
    AlertView view{Kind::Reset, true, 0, 0, 1, 0};
    view.first_ms = 1'765'354'871'000;  // 2025-12-10 08:21:11 UTC
    view.last_ms = view.first_ms + 492'000;
    Facts facts;
    auto [from, to] = ViewerRange(view, facts);
    Require(from == view.first_ms - 600'000 && to == view.last_ms + 600'000,
            "10 minutes either side");
    facts.next_start_ms = view.last_ms + 600'000;
    to = ViewerRange(view, facts).second;
    Require(to == facts.next_start_ms + 300'000, "and what Windows wrote as it started again");
    facts.next_start_ms = view.last_ms + 86'400'001;
    Require(ViewerRange(view, facts).second == view.last_ms + 600'000,
            "but not of a start days later");

    Require(ViewerCommand(L"C:\\Windows\\System32", from, to) ==
                L"\"C:\\Windows\\System32\\mmc.exe\" \"C:\\Windows\\System32\\eventvwr.msc\" "
                L"/c:System /f:\"*[System[(Provider[@Name='nvlddmkm' or @Name='Display' or "
                L"@Name='Microsoft-Windows-WHEA-Logger' or "
                L"@Name='Microsoft-Windows-WER-SystemErrorReporting'] or "
                L"(Provider[@Name='Microsoft-Windows-Kernel-Power'] and EventID=41)) and "
                L"TimeCreated[@SystemTime>='2025-12-10T08:11:11.000Z' and "
                L"@SystemTime<='2025-12-10T08:44:23.000Z']]]\"",
            "the command Event Viewer was seen to accept, plain < and > included");
}

bool Has(const std::wstring& words, const wchar_t* part) {
    return words.find(part) != std::wstring::npos;
}

void TestDriverAlertText() {
    constexpr auto kZh = UiLanguage::TraditionalChinese;
    constexpr auto kEn = UiLanguage::English;
    const AlertTimes times{L"12:03:16", L"12:26:51", L"12-24 12:28"};
    AlertView reset{Kind::Reset, false, 1'000, 9'000, 2, 1, SafePower::Verified, 250};
    Facts facts;
    facts.records.Add(RecordedDays()[44]);
    facts.program = L"player.exe";
    facts.looked = true;
    facts.history = History{3, 1};
    facts.hardware_errors = 0;

    // As it happens: orders, the power limit, and nothing to read.
    const AlertText zh = Describe(reset, facts, kZh, times);
    Require(Has(zh.title, L"TDR") && Has(zh.power, L"250 W") &&
                Has(zh.when, L"重置 2 次、錯誤 1 次") && Has(zh.when, L"12:03:16") &&
                Has(zh.when, L"12:26:51"),
            "the reset alert says what, when, how often, and the power");
    Require(zh.orders.size() == 3 && Has(zh.orders[0], L"存檔") && Has(zh.orders[2], L"重新啟動") &&
                Has(zh.order_note, L"不要關機再開"),
            "and what to do, saving first, with a restart and not a shutdown");
    Require(zh.rows.empty() && zh.checks.empty() && zh.viewer.empty() && !zh.copy.empty(),
            "with nothing to look into yet");
    const AlertText en = Describe(reset, facts, kEn, times);
    Require(Has(en.when, L"2 resets, 1 error ") && Has(en.orders[0], L"Save") &&
                Has(en.order_note, L"not Shut down") && en.viewer.empty(),
            "and in English");

    // Protected is said only when it was read back.
    for (const auto state : {SafePower::Pending, SafePower::Unverified, SafePower::NotConfigured,
                             SafePower::Service, SafePower::Released}) {
        for (const bool later : {false, true}) {
            AlertView other = reset;
            other.safe_power = state;
            other.last_session = other.from_log = later;
            const std::wstring said = Describe(other, facts, kEn, times).power;
            const std::wstring said_zh = Describe(other, facts, kZh, times).power;
            Require(!Has(said, L"in effect"), "no other state may claim safe power is in effect");
            Require(!Has(said_zh, L"已降到") && !Has(said_zh, L"目前保持"),
                    "nor in Traditional Chinese");
        }
    }

    // After the restart: the record, and what to look at in which order.
    AlertView later = reset;
    later.last_session = later.from_log = true;
    const AlertText review = Describe(later, facts, kZh, times);
    Require(Has(review.title, L"上次") && review.orders.empty() && !review.viewer.empty() &&
                Has(review.power, L"目前保持安全功率 250 W"),
            "after the restart it is about looking into it");
    Require(review.rows.size() == 5 && review.rows[0].value == L"nvlddmkm 153" &&
                review.rows[1].value == L"GpuRcReset TDR occurred on GPUID:100" &&
                review.rows[2].value == L"player.exe" && Has(review.rows[2].note, L"不一定") &&
                Has(review.rows[3].value, L"沒有 WHEA") &&
                review.rows[4].value == L"第 3 次重置，上一次 12-24 12:28",
            "with everything that is known");
    Require(review.checks.size() == 3 && Has(review.checks[0], L"驅動"), "the driver first");
    facts.hardware_errors = 2;
    const AlertText broken = Describe(later, facts, kZh, times);
    Require(broken.checks.size() == 4 && Has(broken.checks[0], L"插槽") &&
                Has(broken.rows[3].value, L"2 筆"),
            "unless Windows logged hardware errors: then the slot and the cables");
    later.crashed = true;
    Require(Has(Describe(later, facts, kZh, times).when, L"之後當機（0x116）") &&
                Has(Describe(later, facts, kEn, times).when, L"then a crash (0x116)"),
            "and says when it ended in a crash");

    AlertView waiting = reset;
    waiting.from_log = true;
    const AlertText unrestarted = Describe(waiting, facts, kZh, times);
    Require(Has(unrestarted.title, L"還沒有重新啟動") && unrestarted.checks.empty() &&
                Has(unrestarted.advice, L"重新啟動") && !unrestarted.viewer.empty(),
            "without a restart in between it says that instead");

    // An error, by how often it has happened.
    AlertView error{Kind::Error, false, 1'000, 1'000, 0, 1, SafePower::Verified, 250};
    const auto advice = [&](const unsigned int nth, const UiLanguage language) {
        facts.history = History{nth, 1};
        return Describe(error, facts, language, times).advice;
    };
    Require(Describe(error, facts, kZh, times).when == L"12:03:16 · 錯誤 1 次" &&
                Has(Describe(error, facts, kZh, times).power, L"功率沒有改變"),
            "an error says the limit is unchanged, and one event has one time");
    Require(Has(advice(1, kZh), L"也可能是重置的前兆") && Has(advice(1, kEn), L"first sign"),
            "the first in 7 days may be the start of something");
    Require(Has(advice(3, kZh), L"同一個程式") && Has(advice(3, kEn), L"same program"),
            "one that keeps coming back is worth comparing");
    for (const auto language : {kZh, kEn}) {
        for (const unsigned int nth : {1U, 3U}) {
            Require(Has(advice(nth, language), language == kEn ? L"ave your work" : L"存檔"),
                    "and work is saved either way");
        }
    }
    Require(Describe(error, facts, kEn, times).rows.back().value ==
                L"3rd time; before that 12-24 12:28",
            "which time it is, in English");
    error.from_log = true;
    Require(!advice(3, kZh).starts_with(L"請先存檔"), "read back later there is nothing to save");
    error.from_log = false;

    // While the look-up runs its rows keep their place; what it did not find is
    // not mentioned.
    facts.looked = false;
    facts.history.reset();
    Require(Has(Describe(error, facts, kZh, times).rows.back().value, L"查詢中"), "still looking");
    facts.looked = true;
    const AlertText alone = Describe(error, facts, kZh, times);
    Require(alone.rows.back().label == L"前景程式" && Has(alone.advice, L"存檔"),
            "a look-up that failed leaves its row out, and the advice stands");

    const AlertText none = Describe({}, facts, kEn, times);
    Require(Has(none.title, L"No GPU driver events") && none.viewer.empty() && none.copy.empty(),
            "nothing in the log is said as that");
    facts.unreadable = true;
    Require(Has(Describe({}, facts, kEn, times).title, L"could not be read"),
            "and a log that did not answer is not an empty one");
}

void TestDriverResetController() {
    gtg::ProtectionController armed({});
    (void)armed.ObserveTemperature(0, 45);
    auto decision = armed.DriverReset();
    Require(decision.action == ProtectionAction::ApplySafePower && decision.safe_latched &&
                decision.trip_reason == gtg::TripReason::DriverReset &&
                armed.driver_reset_latched(),
            "a reset trips at any temperature");

    for (int t = 200; t <= 31'000; t += 200)
        (void)armed.ObserveTemperature(t, 45);
    Require(armed.state() == ProtectionState::ReadyToRestore && armed.driver_reset_latched(),
            "a cool card may be restored, by hand");
    bool safe_verified = true;
    const auto failed = gtg::RestoreWithSafeFallback(
        armed, 31'000, 45, safe_verified, [] { return false; }, [] { return true; });
    Require(failed.attempted && !failed.verified && armed.driver_reset_latched(),
            "a restore that could not be verified leaves the reset's latch as it was");
    const auto restored = armed.RequestRestore(31'001, 45);
    Require(restored.action == ProtectionAction::ApplyNormalPower &&
                !armed.driver_reset_latched() && !armed.safe_latched(),
            "the reader's restore ends it");
    (void)armed.ObserveTemperature(31'200, 90);
    Require(armed.safe_latched() && !armed.driver_reset_latched(),
            "a heat trip afterwards is an ordinary one");

    gtg::ProtectionController hot({});
    (void)hot.ObserveTemperature(0, 90);
    Require(
        hot.DriverReset().action == ProtectionAction::ApplySafePower && hot.driver_reset_latched(),
        "a latch held for heat takes on the reset's release rule");

    gtg::ProtectionController lost({});
    (void)lost.SensorUnavailable(0);
    Require(lost.DriverReset().action == ProtectionAction::ApplySafePower,
            "it trips while the sensor is lost as well");
    Require(lost.SensorUnavailable(200).safe_latched && lost.driver_reset_latched(),
            "and stays while reads keep failing");
    Require(lost.SensorRecovered().action == ProtectionAction::ApplySafePower &&
                lost.driver_reset_latched(),
            "and once they come back");

    gtg::ProtectionConfig equal;
    equal.safe_power_w = equal.normal_power_w;
    gtg::ProtectionController monitor(equal);
    Require(monitor.DriverReset().action == ProtectionAction::None && !monitor.safe_latched(),
            "monitoring alone never writes");
    gtg::ProtectionConfig invalid;
    invalid.safe_power_w = invalid.normal_power_w + 100;
    gtg::ProtectionController fault(invalid);
    Require(fault.DriverReset().action == ProtectionAction::None &&
                fault.state() == ProtectionState::Fault,
            "an invalid configuration has no safe power to trust");
    Require(std::string(ToString(gtg::TripReason::DriverReset)) == "DriverReset", "its name");
}

void TestWorkingLimitCheck() {
    Require(gtg::ExceedsWorkingLimit(600'000, 350), "600 W is above a configured 350 W");
    Require(!gtg::ExceedsWorkingLimit(350'000, 350), "the configured limit is not above itself");
    Require(!gtg::ExceedsWorkingLimit(250'000, 350), "a lower limit is never raised");

    gtg::WorkingLimitCheck check;
    Require(!check.Due(0, ProtectionState::Armed, false), "nothing is due before a start");
    check.Arm();
    Require(check.Due(0, ProtectionState::Armed, false), "a start looks once");
    Require(!check.Due(0, ProtectionState::MonitorOnly, false), "monitoring alone never writes");
    Require(!check.Due(0, ProtectionState::Armed, true) &&
                !check.Due(0, ProtectionState::SafeLatched, true),
            "a latched card stays at safe power");
    check.Failed(10'000);
    Require(!check.Due(11'900, ProtectionState::Armed, false) &&
                check.Due(12'000, ProtectionState::Armed, false),
            "a failed write is tried again after 2 s");
    check.Failed(12'000);
    check.Failed(14'000);
    Require(check.GaveUp() && !check.Due(60'000, ProtectionState::Armed, false),
            "three failures end it");
    check.Arm();
    Require(check.Due(60'000, ProtectionState::Armed, false) && !check.GaveUp(),
            "telemetry coming back starts over");
    check.Settled();
    Require(!check.Due(70'000, ProtectionState::Armed, false), "and one good answer settles it");
}

// --- The listener -----------------------------------------------------------

struct Heard {
    std::mutex mutex;
    std::vector<Event> events;
    std::vector<std::uint64_t> marks;

    std::size_t Count() {
        std::scoped_lock lock(mutex);
        return events.size();
    }

    std::uint64_t Mark() {
        std::scoped_lock lock(mutex);
        return marks.empty() ? 0 : marks.back();
    }
};

WatcherOptions Listening(Heard& heard, const std::optional<std::uint64_t> mark) {
    WatcherOptions options;
    options.api = fake_log::Api();
    options.audit_ms = 60'000;
    options.retry_ms = 20;
    options.load_mark = [mark] {
        return mark;
    };
    options.save_mark = [&heard](const std::uint64_t value) {
        std::scoped_lock lock(heard.mutex);
        heard.marks.push_back(value);
    };
    options.on_event = [&heard](const Event& event) {
        std::scoped_lock lock(heard.mutex);
        heard.events.push_back(event);
    };
    return options;
}

bool Primed() {
    std::scoped_lock lock(fake_log::TheLog().mutex);
    return fake_log::TheLog().primed;
}

// How often the log was looked into, as opposed to listened to.
std::size_t LookUps() {
    std::scoped_lock lock(fake_log::TheLog().mutex);
    const auto& queries = fake_log::TheLog().queries;
    return static_cast<std::size_t>(
        std::count_if(queries.begin(), queries.end(), [](const std::wstring& query) {
            return query.find(L"nvlddmkm") != std::wstring::npos &&
                   query.find(L"EventRecordID") == std::wstring::npos;
        }));
}

void RequireNoHandles(const char* when) {
    std::scoped_lock lock(fake_log::TheLog().mutex);
    Require(fake_log::TheLog().open_handles == 0, std::string("event handles left open: ") + when);
}

void TestDriverWatcherLive() {
    fake_log::Reset();
    for (int i = 0; i < 3; ++i)
        (void)fake_log::Write(fake_log::Driver(153, L"TDR occurred", 1'000));
    Heard heard;
    Watcher watcher;
    Require(watcher.Start(Listening(heard, std::nullopt)), "the listener starts");
    Require(WaitFor(Primed), "it reads the subscription down to its end");
    Require(heard.Count() == 0 && heard.Mark() == 3,
            "the very first run only notes where the log stands");

    auto written = fake_log::Driver(153, L"UCodeReset TDR occurred on GPUID:100", 5'000);
    written.large = true;
    (void)fake_log::Write(written);
    Require(WaitFor([&] { return heard.Count() == 1; }), "an event is heard");
    {
        std::scoped_lock lock(heard.mutex);
        const Event& event = heard.events.front();
        Require(event.record == 4 && event.unix_ms == 5'000 && event.provider == L"nvlddmkm" &&
                    event.id == 153 &&
                    event.text == L"\\Device\\Video3 UCodeReset TDR occurred on GPUID:100",
                "with its own values, even when they need a larger buffer");
    }
    Require(WaitFor([&] { return heard.Mark() == 4; }), "and marked as handled");

    for (int i = 0; i < 40; ++i)
        (void)fake_log::Write(fake_log::Driver(13, L"ESR", 6'000));
    Require(WaitFor([&] { return heard.Count() == 41; }), "a burst arrives whole");
    fake_log::Record power{0, 7'000, L"Microsoft-Windows-Kernel-Power", 41, L"", L"", 278};
    (void)fake_log::Write(power);
    Require(WaitFor([&] { return heard.Count() == 42; }), "a stop record too");
    {
        std::scoped_lock lock(heard.mutex);
        Require(heard.events.back().code == 278U, "with its code");
    }
    watcher.Stop();
    (void)fake_log::Write(fake_log::Driver(153, L"TDR occurred", 8'000));
    Sleep(50);
    Require(heard.Count() == 42, "nothing is called after Stop");
    RequireNoHandles("after a live run");
}

void TestDriverWatcherCatchUp() {
    fake_log::Reset();
    for (int i = 0; i < 40; ++i) {
        auto record = fake_log::Driver(153, L"TDR occurred", 1'000 + i);
        record.matches = i % 2 == 0;  // records 1, 3, 5, ... are the driver's
        (void)fake_log::Write(record);
    }
    Heard heard;
    {
        Watcher watcher;
        Require(watcher.Start(Listening(heard, 10)), "the listener starts");
        Require(WaitFor(Primed), "and settles");
        Require(heard.Count() == 15, "it reads what came after the last record handled, once");
        Require(heard.Mark() == 40, "and moves on past what was not for it");
    }

    // Written between subscribing and reading what is there: both have it.
    fake_log::TheLog().primed = false;  // the last listener's; nobody is reading now
    fake_log::TheLog().as_it_subscribes = fake_log::Driver(153, L"TDR occurred", 5'000);
    Heard both;
    {
        Watcher watcher;
        Require(watcher.Start(Listening(both, 40)), "the listener starts");
        Require(WaitFor(Primed), "and settles");
        Require(both.Count() == 1 && both.Mark() == 41, "a record found twice is handled once");
    }

    // Cleared since: everything in the log is new, whatever its numbers.
    fake_log::Reset();
    (void)fake_log::Write(fake_log::Driver(153, L"TDR occurred", 1'000));
    Heard cleared;
    {
        Watcher watcher;
        Require(watcher.Start(Listening(cleared, 500)), "the listener starts");
        Require(WaitFor(Primed) && cleared.Count() == 1 && cleared.Mark() == 1,
                "a cleared log is read from its start");
    }

    // Rotated: the oldest records are gone; what is left is still read.
    fake_log::Reset();
    auto first = fake_log::Driver(153, L"TDR occurred", 1'000);
    first.number = 900;
    (void)fake_log::Write(first);
    Heard rotated;
    {
        Watcher watcher;
        Require(watcher.Start(Listening(rotated, 500)), "the listener starts");
        Require(WaitFor(Primed) && rotated.Count() == 1 && rotated.Mark() == 900,
                "a rotated log is read from what it still holds");
    }
    RequireNoHandles("after catching up");
}

void TestDriverWatcherRecovers() {
    fake_log::Reset();
    fake_log::TheLog().fail_subscribe = RPC_S_SERVER_UNAVAILABLE;
    Heard heard;
    Watcher watcher;
    Require(watcher.Start(Listening(heard, 0)), "the listener starts");
    Require(WaitFor([] {
                std::scoped_lock lock(fake_log::TheLog().mutex);
                return fake_log::TheLog().subscriptions >= 3;
            }),
            "it keeps trying while the Event Log service is away");
    (void)fake_log::Write(fake_log::Driver(153, L"TDR occurred", 1'000));
    {
        std::scoped_lock lock(fake_log::TheLog().mutex);
        fake_log::TheLog().fail_subscribe = 0;
    }
    Require(WaitFor([&] { return heard.Count() == 1; }), "and reads what was written meanwhile");
    Require(WaitFor(Primed), "and listens again");

    // The subscription ends under it.
    {
        std::scoped_lock lock(fake_log::TheLog().mutex);
        fake_log::TheLog().end_subscription = ERROR_EVT_QUERY_RESULT_STALE;
    }
    (void)fake_log::Write(fake_log::Driver(153, L"TDR occurred", 2'000));
    Require(WaitFor([&] { return heard.Count() == 2; }),
            "a subscription that ends is replaced, and nothing is lost or doubled");
    (void)fake_log::Write(fake_log::Driver(153, L"TDR occurred", 2'500));
    Require(WaitFor([&] { return heard.Count() == 3; }, 2'000), "and the new one is heard as well");
    watcher.Stop();

    // One that goes deaf without saying so.
    fake_log::Reset();
    Heard deaf;
    auto options = Listening(deaf, 0);
    options.audit_ms = 100;
    Require(watcher.Start(std::move(options)), "the listener starts again");
    Require(WaitFor(Primed), "and settles");
    int before = 0;
    {
        std::scoped_lock lock(fake_log::TheLog().mutex);
        fake_log::TheLog().deaf = true;
        before = fake_log::TheLog().subscriptions;
    }
    (void)fake_log::Write(fake_log::Driver(153, L"TDR occurred", 3'000));
    Require(WaitFor([&] { return deaf.Count() == 1; }), "the log itself is asked now and then");
    Require(WaitFor([&] {
                std::scoped_lock lock(fake_log::TheLog().mutex);
                return fake_log::TheLog().subscriptions == before + 1;
            }),
            "and a deaf subscription is replaced");
    watcher.Stop();
    Sleep(20);
    Require(deaf.Count() == 1, "the record is handled once");
    RequireNoHandles("after recovering");
}

void TestDriverLookup() {
    fake_log::Reset();
    constexpr std::int64_t kReset = 1'765'354'871'000;
    const auto write = [](const fake_log::Record& record) {
        (void)fake_log::Write(record);
    };
    write(fake_log::Driver(153, L"TDR occurred", kReset - 8 * 86'400'000LL));
    write(fake_log::Driver(153, L"TDR occurred", kReset - 86'400'000LL));
    write(fake_log::Hardware(kReset - 600'001));
    write(fake_log::Hardware(kReset - 500'000));
    write(fake_log::Driver(153, L"UCodeReset TDR occurred", kReset));
    write(fake_log::Hardware(kReset + 1'000));
    write(fake_log::Start(kReset + 420'000));
    write(fake_log::Crash(kReset + 425'000));
    write(fake_log::Start(kReset + 9'000'000));
    write(fake_log::Driver(153, L"Error occurred on GPUID: 100", kReset + 90'000'000));

    std::mutex mutex;
    std::vector<Found> answers;
    const auto done = [&](const Found& found) {
        std::scoped_lock lock(mutex);
        answers.push_back(found);
    };
    const auto answered = [&](const std::size_t count) {
        return WaitFor([&] {
            std::scoped_lock lock(mutex);
            return answers.size() == count;
        });
    };
    const WevtApi& api = *fake_log::Api();
    {
        Lookup lookup;
        Require(lookup.Start(api, true, done) && answered(1), "it looks for the last reset");
        const Found& reset = answers[0];
        Require(reset.episode && reset.episode->crashed && reset.episode->first_ms == kReset &&
                    reset.episode->first_record == 5 && reset.episode->last_record == 8,
                "with the crash it ended in, whatever came later");
        Require(reset.facts.looked && reset.facts.history->nth == 2 &&
                    reset.facts.history->previous_ms == kReset - 86'400'000LL,
                "and counts back 7 days");
        Require(reset.facts.hardware_errors == 2U, "hardware errors within 10 minutes");
        Require(reset.facts.next_start_ms == kReset + 420'000, "and the next start of Windows");

        Require(lookup.Start(api, false, done) && answered(2), "or for the last event");
        Require(answers[1].episode->kind == Kind::Error && answers[1].facts.history->nth == 3 &&
                    !answers[1].facts.hardware_errors,
                "an error, the third in 7 days");

        // One at a time, and of those waiting only the newest.
        {
            std::scoped_lock lock(fake_log::TheLog().mutex);
            fake_log::TheLog().query_ms = 50;
        }
        const std::size_t before = LookUps();
        Require(lookup.Start(api, true, done) && WaitFor([&] { return LookUps() > before; }),
                "one runs");
        for (const bool resets_only : {false, true, false})
            Require(lookup.Start(api, resets_only, done), "it takes another");
        Require(answered(4), "the one running and the newest answer");
        Sleep(50);
        Require(LookUps() == before + 2 && answers.size() == 4 &&
                    answers[3].episode->kind == Kind::Error,
                "and no other");

        // A log that does not answer, or holds nothing.
        {
            std::scoped_lock lock(fake_log::TheLog().mutex);
            fake_log::TheLog().query_ms = 0;
            fake_log::TheLog().fail_query = RPC_S_SERVER_UNAVAILABLE;
        }
        Require(lookup.Start(api, false, done) && answered(5) && answers[4].facts.looked &&
                    answers[4].facts.unreadable && !answers[4].episode,
                "a log that does not answer ends it as well, and is said to be one");
        fake_log::Reset();
        Require(lookup.Start(api, false, done) && answered(6) && !answers[5].facts.unreadable &&
                    !answers[5].episode,
                "an empty one is not");

        // A flood: the newest 5,000.
        for (int i = 0; i < 6'000; ++i)
            write(fake_log::Driver(14, L"CMDre", kReset + i));
        Require(lookup.Start(api, false, done) && answered(7) &&
                    answers[6].episode->errors == 5'000 &&
                    answers[6].episode->last_ms == kReset + 5'999,
                "a flood is read from its end, and only so far");
        Require(!answers[6].facts.history, "and then not called the first in 7 days");
    }
    RequireNoHandles("after looking things up");

    // Stop does not wait for a service that hangs, and nothing is called back.
    {
        std::scoped_lock lock(fake_log::TheLog().mutex);
        fake_log::TheLog().query_ms = 2'600;
    }
    const ULONGLONG started = GetTickCount64();
    {
        Lookup lookup;
        Require(lookup.Start(api, false, done), "it starts");
        Sleep(50);
    }
    Require(GetTickCount64() - started < 2'500, "stopping takes 2 s at most");
    Require(WaitFor([] {
                std::scoped_lock lock(fake_log::TheLog().mutex);
                return fake_log::TheLog().open_handles == 0;
            }),
            "the read ends by itself");
    Sleep(20);
    Require(answers.size() == 7, "and is told to nobody");
}

// A service so slow that the time for it runs out half way.
void TestDriverSlowLog() {
    fake_log::Reset();
    for (int i = 0; i < 20; ++i)
        (void)fake_log::Write(fake_log::Driver(153, L"TDR occurred", 1'765'354'871'000 + i));
    {
        std::scoped_lock lock(fake_log::TheLog().mutex);
        fake_log::TheLog().query_ms = 1'800;
    }
    std::atomic<bool> answered{false};
    Found found;
    Lookup lookup;
    const auto done = [&](const Found& answer) {
        found = answer;
        answered = true;
    };
    Require(lookup.Start(*fake_log::Api(), true, done) &&
                WaitFor([&] { return answered.load(); }, 15'000),
            "it ends");
    Require(found.episode && found.episode->resets == 20 && !found.facts.unreadable,
            "with what it has read");
    Require(!found.facts.history && !found.facts.hardware_errors,
            "and without a word on what it had no time to look at");
}

// This Windows' own log, read only.
void TestDriverLookupSystemLog() {
    const WevtApi* api = SystemWevtApi();
    Require(api != nullptr, "wevtapi.dll has the functions");
    for (const bool resets_only : {true, false}) {
        std::atomic<bool> answered{false};
        Found found;
        Lookup lookup;
        const ULONGLONG started = GetTickCount64();
        Require(lookup.Start(*api, resets_only,
                             [&](const Found& answer) {
                                 found = answer;
                                 answered = true;
                             }),
                "the look-up starts");
        Require(WaitFor([&] { return answered.load(); }, 20'000), "and answers");
        Require(found.facts.looked && !found.facts.unreadable && !found.facts.windows.empty(),
                "the log can be read, and Windows has a version");
        std::printf("  look-up %llu ms, episode %d\n", GetTickCount64() - started,
                    found.episode.has_value());
        if (!found.episode) continue;
        Require(!found.episode->records.first.empty() && found.facts.history.has_value(),
                "what it found is whole");
        Require(found.facts.hardware_errors.has_value() == (found.episode->kind == Kind::Reset),
                "the service accepts the question about hardware errors");
    }

    const std::wstring program = ProgramInFront();
    Require(program.find_first_of(L"\\/:") == std::wstring::npos,
            "the program in front is a file name, never a path");
}

// This Windows' own log, read only.
void TestDriverWatcherSystemLog() {
    const WevtApi* api = SystemWevtApi();
    Require(api != nullptr, "wevtapi.dll has the functions");
    Heard heard;
    auto options = Listening(heard, 0);
    options.api = api;
    Watcher watcher;
    Require(watcher.Start(std::move(options)), "the listener starts");
    Require(WaitFor([&] { return heard.Mark() > 0; }, 20'000),
            "it reads the System log to its end");
    const ULONGLONG started = GetTickCount64();
    watcher.Stop();
    Require(GetTickCount64() - started < 2'000, "and stops at once");

    std::scoped_lock lock(heard.mutex);
    for (std::size_t i = 0; i < heard.events.size(); ++i) {
        const Event& event = heard.events[i];
        Require(event.provider == kNvidiaDriver || event.provider == kDisplay ||
                    event.provider == kKernelPower,
                "only what was asked for");
        Require(i == 0 || event.record > heard.events[i - 1].record, "in the log's order");
        Require(event.provider != kKernelPower || event.code.has_value(),
                "a stop record always has its code");
    }
}

// --- The alert window and the parts together ----------------------------------

// Off every monitor and silent: a test must not cover or startle anyone.
AlertOptions Unseen() {
    AlertOptions options;
    options.language = [] {
        return UiLanguage::English;
    };
    options.position = POINT{-32'000, -32'000};
    options.sound = false;
    // Nor open programs or touch their clipboard.
    options.open_viewer = [](const std::wstring&) {
        return true;
    };
    options.copy = [](const std::wstring&) {
        return true;
    };
    return options;
}

std::wstring Title(const HWND window) {
    wchar_t text[200]{};
    GetWindowTextW(window, text, 200);
    return text;
}

HWND WaitForWindow(const AlertWindow& alert) {
    (void)WaitFor([&] { return alert.Window() && IsWindowVisible(alert.Window()); });
    return alert.Window();
}

void PressButton(const HWND window) {
    RECT client{};
    GetClientRect(window, &client);
    const UINT dpi = GetDpiForWindow(window);
    const int x = client.right - MulDiv(18 + 50, static_cast<int>(dpi), 96);
    const int y = client.bottom - MulDiv(16 + 15, static_cast<int>(dpi), 96);
    PostMessageW(window, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
}

// Where the window itself says its buttons are, from the left.
std::vector<int> ButtonsOf(const HWND window) {
    RECT client{};
    GetClientRect(window, &client);
    const int y = client.bottom - MulDiv(16 + 15, static_cast<int>(GetDpiForWindow(window)), 96);
    std::vector<int> middles;
    int began = -1;
    for (int x = 0; x <= client.right; ++x) {
        POINT point{x, y};
        ClientToScreen(window, &point);
        const bool on =
            SendMessageW(window, WM_NCHITTEST, 0, MAKELPARAM(point.x, point.y)) == HTCLIENT;
        if (on && began < 0) began = x;
        if (!on && began >= 0) middles.push_back((began + x) / 2);
        if (!on) began = -1;
    }
    return middles;
}

void Click(const HWND window, const int x) {
    RECT client{};
    GetClientRect(window, &client);
    const int y = client.bottom - MulDiv(16 + 15, static_cast<int>(GetDpiForWindow(window)), 96);
    PostMessageW(window, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
}

SIZE SizeOf(const HWND window) {
    RECT at{};
    GetWindowRect(window, &at);
    return {at.right - at.left, at.bottom - at.top};
}

// Every form of it, in both languages and at every scale a monitor may have.
void TestDriverAlertLayout() {
    const HDC dc = CreateCompatibleDC(nullptr);
    const std::vector<Event> events = RecordedDays();
    for (int form = 0; form < 5; ++form) {
        AlertView view{form == 0 ? Kind::Error : Kind::Reset, form == 2, 1'000, 9'000, 506, 1};
        view.from_log = form >= 2;
        view.safe_power = SafePower::Unverified;
        if (form == 4) view = {};
        Facts facts;
        facts.records.Add(events[44]);
        facts.program = L"a-program-with-a-rather-long-name-of-its-own.exe";
        for (const auto language : {UiLanguage::TraditionalChinese, UiLanguage::English}) {
            for (const UINT dpi : {96U, 120U, 144U, 168U, 192U, 240U}) {
                for (const Facts& one : Outcomes(facts)) {
                    const AlertText text =
                        Describe(view, one, language,
                                 {L"12-24 12:03:16", L"12-24 12:26:51", L"12-24 12:28"});
                    AlertButtons buttons;
                    const SIZE size = PaintAlert(dc, text, view, dpi, {}, false, &buttons);
                    const RECT& last = IsRectEmpty(&buttons.copy) ? buttons.viewer : buttons.copy;
                    Require(last.right <= buttons.dismiss.left && buttons.dismiss.right < size.cx,
                            "the buttons fit beside each other");
                    Require(buttons.viewer.right <= buttons.copy.left || form == 1 || form == 4,
                            "and do not overlap");
                    PaintState taller;
                    taller.least_height = size.cy + 40;
                    AlertButtons lower;
                    Require(
                        PaintAlert(dc, text, view, dpi, taller, false, &lower).cy == size.cy + 40 &&
                            lower.dismiss.top == buttons.dismiss.top + 40,
                        "room kept for more puts the buttons at the bottom");
                }
            }
        }
    }
    DeleteDC(dc);
}

void TestDriverAlertButtons() {
    std::mutex mutex;
    std::vector<std::wstring> commands;
    std::vector<std::wstring> copies;
    std::atomic<int> asked{0};
    AlertOptions options = Unseen();
    options.product = L"GPU Thermal Guard 9.9.9";
    options.program_in_front = [&] {
        ++asked;
        return std::wstring(L"player.exe");
    };
    options.open_viewer = [&](const std::wstring& command) {
        std::scoped_lock lock(mutex);
        commands.push_back(command);
        return true;
    };
    options.copy = [&](const std::wstring& text) {
        std::scoped_lock lock(mutex);
        copies.push_back(text);
        return true;
    };
    AlertWindow alert(std::move(options));

    constexpr std::int64_t kError = 1'765'354'871'000;
    const Event event{
        7,           kError, L"nvlddmkm", 153, L"\\Device\\Video3 Error occurred on GPUID: 100",
        std::nullopt};
    const Report report{.kind = Kind::Error, .unix_ms = kError, .just_now = true, .record = 7};
    (void)alert.Observe(report, event);
    const HWND window = WaitForWindow(alert);
    Require(window && alert.Known().program == L"player.exe", "it names the program in front");
    (void)alert.Observe({.kind = Kind::Error, .unix_ms = kError + 5, .record = 8}, event);
    Require(asked == 1, "which is asked for once, as it is raised");

    // The look-up arrives; whatever it says, nothing moves.
    const SIZE before = SizeOf(window);
    const std::vector<int> buttons = ButtonsOf(window);
    Require(buttons.size() == 3, "an error has three buttons");
    for (const unsigned int nth : {0U, 1U, 3U}) {
        Facts found;
        found.looked = true;
        if (nth > 0) found.history = History{nth, kError - 86'400'000};
        found.driver = L"621.47";
        found.windows = L"10.0.26300.1";
        alert.SetFound(found);
        SendMessageW(window, WM_NULL, 0, 0);
        const SIZE after = SizeOf(window);
        Require(after.cx == before.cx && after.cy == before.cy && ButtonsOf(window) == buttons,
                "the window keeps its size and its buttons their place");
    }
    Require(alert.Known().program == L"player.exe" && alert.Known().records.first.size() == 2,
            "what the alert knew itself stays");

    const auto topmost = [&] {
        return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    };
    Click(window, buttons[0]);
    Require(WaitFor([&] { return !topmost(); }), "Event Viewer is not covered by the alert");
    {
        std::scoped_lock lock(mutex);
        Require(commands.size() == 1 && Has(commands[0], L"\\mmc.exe\" \"") &&
                    Has(commands[0], L"@SystemTime>='2025-12-10T08:11:11.000Z'"),
                "it opens at the time of the event");
    }
    Click(window, buttons[1]);
    Require(WaitFor([&] {
                std::scoped_lock lock(mutex);
                return copies.size() == 1;
            }),
            "the details can be copied");
    const std::wstring text = copies[0];
    Require(Has(text, L"GPU Thermal Guard 9.9.9 · Windows 10.0.26300.1 · NVIDIA 621.47") &&
                Has(text, L"In front: player.exe") && Has(text, L"3rd time") &&
                Has(text, L"nvlddmkm 153  Error occurred on GPUID: 100"),
            "with the versions, the program and the driver's own words");
    wchar_t name[256]{};
    DWORD length = 256;
    Require(GetComputerNameW(name, &length) && !Has(text, name), "but not this computer's name");
    Require(!Has(text, L":\\") && !Has(text, L"\\Device"), "nor any path");
    // Longer than it takes to put itself on top again.
    Sleep(2'200);
    Require(IsWindow(window) && !topmost(), "neither button takes the alert down");

    // The reset it becomes: on top again, two buttons, no Event Viewer.
    (void)alert.Observe({.kind = Kind::Reset, .unix_ms = kError + 9'000, .record = 9}, event);
    Require(WaitFor(topmost), "raised again it is on top again");
    Require(ButtonsOf(window).size() == 2, "a reset now offers no Event Viewer");
    Click(window, buttons[0]);
    Sleep(50);
    {
        std::scoped_lock lock(mutex);
        Require(commands.size() == 1, "nor opens one");
    }
    Require(alert.ShowAgain() && WaitFor([&] { return ButtonsOf(window).size() == 3; }),
            "asked for by the reader, it does");
    alert.Close();
    Require(!alert.ShowAgain(), "with none up there is nothing to bring back");
}

void TestDriverAlertWindow() {
    const HWND front = GetForegroundWindow();
    std::atomic<int> dismissed{0};
    AlertOptions options = Unseen();
    options.on_dismissed = [&](const AlertView&) {
        ++dismissed;
    };
    AlertWindow alert(std::move(options));
    Require(alert.Window() == nullptr, "no window and no thread until there is something to say");

    (void)alert.Observe({Kind::Error, 1'000, false});
    HWND window = WaitForWindow(alert);
    Require(window && Title(window).starts_with(L"The driver reported a GPU error"),
            "an error raises it");
    const auto style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    Require((style & WS_EX_TOPMOST) && (style & WS_EX_NOACTIVATE) && (style & WS_EX_APPWINDOW),
            "on top, never activated, with a taskbar button");
    Require(GetForegroundWindow() != window && GetForegroundWindow() == front,
            "the reader keeps the focus");
    Require(SendMessageW(window, WM_MOUSEACTIVATE, 0, 0) == MA_NOACTIVATE,
            "a click does not take it either");

    RECT before{};
    GetWindowRect(window, &before);
    Require(before.bottom - before.top > 100 && before.right - before.left > 300, "it has a size");
    (void)alert.Observe({Kind::Reset, 2'000, false});
    Require(WaitFor([&] { return Title(window).starts_with(L"The GPU driver was reset"); }),
            "a reset changes the same window");
    Require(alert.Window() == window, "one window per alert");
    alert.SetSafePower(SafePower::Verified, 250);
    Require(alert.View().safe_power == SafePower::Verified, "and safe power is said in place");

    // Clicking elsewhere on it does nothing; the button dismisses it.
    PostMessageW(window, WM_LBUTTONUP, 0, MAKELPARAM(5, 5));
    Sleep(50);
    Require(IsWindow(window), "only the button dismisses it");
    PressButton(window);
    Require(WaitFor([&] { return !IsWindow(window); }) && dismissed == 1, "the button does");
    Require(alert.Window() == nullptr, "and it is gone");

    (void)alert.Observe({Kind::Reset, 3'000, false});
    Sleep(50);
    Require(alert.Window() == nullptr, "more of the same episode stays quiet");
    (void)alert.Observe({Kind::Reset, 200'000, false});
    window = WaitForWindow(alert);
    Require(window && alert.View().resets == 1, "a new episode raises a new one");

    // The taskbar's own close is a dismissal as well. A new episode that comes
    // at that very moment is never dismissed unseen, whichever is first.
    for (int i = 0; i < 20; ++i) {
        PostMessageW(window, WM_CLOSE, 0, 0);
        if (i % 2 == 0) Sleep(i);
        (void)alert.Observe({Kind::Reset, 400'000 + i * 100'000LL, false});
        Require(WaitFor([&] { return alert.Window() && IsWindowVisible(alert.Window()); }),
                "it shows");
        Sleep(20);
        window = alert.Window();
        Require(window != nullptr, "and stays");
    }
    alert.Close();
    Require(!IsWindow(window), "GTG exiting takes it down");
}

struct Journal {
    std::mutex mutex;
    std::string steps;

    void Add(const char step) {
        std::scoped_lock lock(mutex);
        steps.push_back(step);
    }

    std::string Read() {
        std::scoped_lock lock(mutex);
        return steps;
    }
};

MonitorOptions Together(Journal& journal, const std::uint64_t mark) {
    MonitorOptions options;
    options.api = fake_log::Api();
    options.audit_ms = 60'000;
    options.retry_ms = 20;
    options.load_mark = [mark]() -> std::optional<std::uint64_t> {
        return mark;
    };
    options.save_mark = [&journal](std::uint64_t) {
        journal.Add('m');
    };
    options.save_reset = [&journal] {
        journal.Add('s');
    };
    options.alert = Unseen();
    return options;
}

// What GTG keeps in the registry between two runs.
struct Kept {
    std::mutex mutex;
    std::optional<std::uint64_t> reviewed;
    EventProgram program;
    bool reset{};

    std::optional<std::uint64_t> Reviewed() {
        std::scoped_lock lock(mutex);
        return reviewed;
    }

    MonitorOptions Into(MonitorOptions options) {
        options.load_reset = [this] {
            return reset;
        };
        options.load_reviewed = [this] {
            return Reviewed();
        };
        options.save_reviewed = [this](const std::uint64_t record) {
            std::scoped_lock lock(mutex);
            reviewed = record;
        };
        options.load_program = [this] {
            std::scoped_lock lock(mutex);
            return program;
        };
        options.save_program = [this](const EventProgram& given) {
            std::scoped_lock lock(mutex);
            program = given;
        };
        return options;
    }
};

void TestDriverMonitorOrder() {
    fake_log::Reset();
    const std::int64_t now = UnixNowMs();
    // Written before GTG started: an old error, and one from before the restart.
    (void)fake_log::Write(fake_log::Driver(13, L"ESR", now - kStaleErrorMs - 1'000));
    (void)fake_log::Write(
        fake_log::Driver(13, L"ESR", now - static_cast<std::int64_t>(GetTickCount64()) - 60'000));
    Journal journal;
    Kept kept;
    auto options = kept.Into(Together(journal, 0));
    options.alert.program_in_front = [] {
        return std::wstring(L"player.exe");
    };
    Monitor monitor(std::move(options));
    bool shown_first = false;
    std::size_t looked_before = 0;
    monitor.Start([&] {
        shown_first = monitor.alert().View().kind == Kind::Reset;
        looked_before = LookUps();
        journal.Add('a');
    });
    Require(WaitFor(Primed), "it settles");
    Require(!monitor.alert().Window(), "old errors are not news");

    (void)fake_log::Write(fake_log::Driver(153, L"Error occurred on GPUID: 100", UnixNowMs()));
    Require(WaitForWindow(monitor.alert()) != nullptr, "a new one is");
    Require(journal.Read().find_first_of("as") == std::string::npos,
            "an error neither asks for safe power nor is remembered as a reset");
    Require(WaitFor([&] { return monitor.alert().Known().looked; }) && LookUps() == 1 &&
                monitor.alert().Known().history->nth >= 2,
            "the log is looked into once for it, and has the old ones too");
    {
        std::scoped_lock lock(kept.mutex);
        Require(kept.program.record == 3 && kept.program.name == L"player.exe",
                "the program in front is kept with the record it belongs to");
    }

    (void)fake_log::Write(fake_log::Driver(153, L"UCodeReset TDR occurred", UnixNowMs()));
    Require(WaitFor([&] { return journal.Read().ends_with("asm"); }),
            "a reset asks for safe power, then is remembered, then marked as read");
    Require(shown_first, "and the alert came before all of them");
    Require(looked_before == 1 && WaitFor([&] { return LookUps() == 2; }),
            "the look into the log comes after all of them");
    monitor.Stop();
    Require(!monitor.alert().Window(), "stopping takes the alert down");
}

void TestDriverMonitorSaysUnconfirmed() {
    fake_log::Reset();
    Journal journal;
    auto options = Together(journal, 0);
    options.confirm_ms = 300;
    Monitor monitor(std::move(options));
    monitor.Start([] {});
    Require(WaitFor(Primed), "it settles");
    Sleep(400);  // longer than the wait: only a reset starts it

    const auto shown = [&] {
        return monitor.alert().View().safe_power;
    };
    (void)fake_log::Write(fake_log::Driver(153, L"UCodeReset TDR occurred", UnixNowMs()));
    Require(WaitForWindow(monitor.alert()) != nullptr, "the alert is up");
    monitor.SafePowerChanged(SafePower::Pending, 0);
    Require(shown() == SafePower::Pending, "a reset just heard of is still being acted on");
    Sleep(400);
    monitor.SafePowerChanged(SafePower::Pending, 0);
    Require(shown() == SafePower::Unverified, "nobody confirmed it: the alert says so");
    monitor.SafePowerChanged(SafePower::Verified, 250);
    Require(shown() == SafePower::Verified, "a late confirmation is still one");
    monitor.SafePowerChanged(SafePower::Pending, 0);
    Require(shown() == SafePower::Pending, "a replaced Tray gets the same time again");
    monitor.SafePowerChanged(SafePower::Unverified, 250);
    monitor.SafePowerChanged(SafePower::Pending, 0);
    Require(shown() == SafePower::Unverified, "but not after a write that failed");
    monitor.SafePowerChanged(SafePower::Released, 0);
    monitor.SafePowerChanged(SafePower::Pending, 0);
    Require(shown() == SafePower::Released, "and the reader's restore is not taken back");
    monitor.Stop();
}

void TestDriverMonitorAfterRestart() {
    fake_log::Reset();
    const std::int64_t started = UnixNowMs() - static_cast<std::int64_t>(GetTickCount64());
    (void)fake_log::Write(fake_log::Driver(153, L"GpuRcReset TDR occurred", started - 90'000));
    (void)fake_log::Write(fake_log::Crash(started + 15'000, 278));
    Journal journal;
    Kept kept;
    kept.reviewed = 0;
    Monitor monitor(kept.Into(Together(journal, 1)));
    monitor.Start([&] { journal.Add('a'); });
    const HWND window = WaitForWindow(monitor.alert());
    Require(window && Title(window).starts_with(L"The last GPU driver reset"),
            "a reset that took the machine down is told at the next start, as the past");
    Require(WaitFor([&] { return journal.Read().find('a') != std::string::npos; }) &&
                journal.Read().find('s') != std::string::npos,
            "and safe power is asked for");
    Require(WaitFor([&] { return monitor.alert().View().resets == 1; }),
            "the log has the reset the crash came from");
    const AlertView view = monitor.alert().View();
    Require(view.last_session && view.crashed && view.first_ms == started - 90'000 &&
                monitor.alert().Window() == window && LookUps() == 1,
            "one alert for both, looked up once");
    PressButton(window);
    Require(WaitFor([&] { return kept.Reviewed() == 2U; }), "dismissed, it has been looked into");
    monitor.Stop();
}

// A reset an earlier run of GTG heard of, which took nothing down.
void TestDriverMonitorReview() {
    fake_log::Reset();
    const std::int64_t started = UnixNowMs() - static_cast<std::int64_t>(GetTickCount64());
    (void)fake_log::Write(fake_log::Driver(153, L"UCodeReset TDR occurred", started - 90'000));
    (void)fake_log::Write(fake_log::Driver(14, L"CMDre", started - 89'000));
    (void)fake_log::Write(fake_log::Hardware(started - 80'000));

    Journal journal;
    Kept kept;
    kept.program = {1, L"player.exe"};
    kept.reset = true;
    const auto shows = [&](const bool dismiss) {
        const std::size_t before = LookUps();
        Monitor monitor(kept.Into(Together(journal, 3)));
        monitor.Start([&] { journal.Add('a'); });
        // The first run that knows of it looks for nothing.
        if (!WaitFor([&] { return LookUps() > before; }, 400)) return false;
        const HWND window = WaitFor([&] { return monitor.alert().Up(); }, 400)
                                ? WaitForWindow(monitor.alert())
                                : nullptr;
        if (!window) return false;

        const Facts known = monitor.alert().Known();
        const AlertView view = monitor.alert().View();
        Require(Title(window).starts_with(L"The last GPU driver reset") && view.resets == 1 &&
                    view.errors == 1 && known.program == L"player.exe" &&
                    known.hardware_errors == 1U,
                "the record comes back with what there is to know");
        monitor.SafePowerChanged(SafePower::Pending, 0);
        Require(monitor.alert().View().safe_power == SafePower::Pending,
                "a reset still held is waited for, not called released");
        if (dismiss) {
            PressButton(window);
            Require(WaitFor([&] { return !monitor.alert().Up(); }), "it can be dismissed");
        }
        monitor.Stop();
        return true;
    };

    Require(!shows(false) && kept.Reviewed() == 3U, "the first run takes old resets as known");
    kept.reviewed = 0;
    Require(shows(false) && shows(false), "one nobody has looked into comes back at every start");
    Require(shows(true) && kept.Reviewed() == 2U, "until it is dismissed");
    Require(!shows(false), "and then not again");
    Require(journal.Read().find_first_of("as") == std::string::npos,
            "showing it asks for nothing and remembers nothing");
    kept.reviewed = 500;
    Require(shows(false), "numbers from before the log was cleared hide nothing");

    // Restoring normal power settles it too.
    kept.reviewed = 0;
    {
        const std::size_t before = LookUps();
        Monitor monitor(kept.Into(Together(journal, 3)));
        monitor.Start([] {});
        Require(WaitFor([&] { return LookUps() > before; }), "it settles");
        monitor.SafePowerChanged(SafePower::Verified, 250);
        Require(kept.Reviewed() == 0U, "holding safe power settles nothing");
        monitor.SafePowerChanged(SafePower::Released, 0);
        Require(kept.Reviewed() == 3U, "the reader's restore does");
        monitor.Stop();
    }

    // GTG started again, Windows did not: the advice is to restart, and it comes
    // back after that.
    fake_log::Reset();
    (void)fake_log::Write(fake_log::Driver(153, L"UCodeReset TDR occurred", UnixNowMs() - 5'000));
    kept.reviewed = 0;
    Monitor monitor(kept.Into(Together(journal, 1)));
    monitor.Start([] {});
    const HWND window = WaitForWindow(monitor.alert());
    Require(window && Has(Title(window), L"Windows has not restarted since"), "it says so");
    PressButton(window);
    Require(WaitFor([&] { return !monitor.alert().Up(); }) && kept.Reviewed() == 0U,
            "dismissing that is not having looked into it");
    monitor.Stop();
}

void TestDriverMonitorShowLast() {
    fake_log::Reset();
    (void)fake_log::Write(
        fake_log::Driver(153, L"Error occurred on GPUID: 100", UnixNowMs() - 3'600'000));
    Journal journal;
    Kept kept;
    kept.program = {1, L"player.exe"};
    kept.reviewed = 1;
    Monitor monitor(kept.Into(Together(journal, 1)));
    monitor.Start([] {});
    Require(WaitFor(Primed) && WaitFor([] { return LookUps() == 1; }), "it settles");
    Sleep(50);
    Require(!monitor.alert().Up(), "an old error is not news");

    monitor.ShowLast();
    HWND window = WaitForWindow(monitor.alert());
    Require(window && Title(window).starts_with(L"The driver reported a GPU error") &&
                monitor.alert().Known().program == L"player.exe" &&
                monitor.alert().Known().history->nth == 1 && ButtonsOf(window).size() == 3,
            "but the reader can see it again, with everything about it");
    monitor.ShowLast();
    Sleep(50);
    Require(monitor.alert().Window() == window && LookUps() == 2, "asked twice, there is one");
    PressButton(window);
    Require(WaitFor([&] { return !monitor.alert().Up(); }), "it can be dismissed");

    kept.program = {99, L"another.exe"};
    monitor.ShowLast();
    window = WaitForWindow(monitor.alert());
    Require(window && monitor.alert().Known().program.empty(),
            "a program kept for another event is not named");
    PressButton(window);
    Require(WaitFor([&] { return !monitor.alert().Up(); }), "it can be dismissed");

    // A reset now, and then asked about: the same window, with the record.
    (void)fake_log::Write(fake_log::Driver(153, L"UCodeReset TDR occurred", UnixNowMs()));
    window = WaitForWindow(monitor.alert());
    Require(window && ButtonsOf(window).size() == 2, "a reset now has no Event Viewer");
    monitor.ShowLast();
    Require(WaitFor([&] { return ButtonsOf(window).size() == 3; }) &&
                monitor.alert().Window() == window,
            "until the reader asks");
    PressButton(window);
    Require(WaitFor([&] { return !monitor.alert().Up(); }), "it can be dismissed");

    fake_log::Reset();
    monitor.ShowLast();
    window = WaitForWindow(monitor.alert());
    Require(window && Title(window).starts_with(L"No GPU driver events") &&
                ButtonsOf(window).size() == 1,
            "with nothing in the log it says that");
    PressButton(window);
    Require(WaitFor([&] { return !monitor.alert().Up(); }), "it can be dismissed");
    {
        std::scoped_lock lock(fake_log::TheLog().mutex);
        fake_log::TheLog().fail_query = RPC_S_SERVER_UNAVAILABLE;
    }
    monitor.ShowLast();
    window = WaitForWindow(monitor.alert());
    Require(window && Title(window).starts_with(L"The System log could not be read"),
            "and a log that does not answer is not an empty one");
    monitor.Stop();
}

// --- The supervisor -------------------------------------------------------------

struct FakeEvents final : gtg::supervision::DriverEvents {
    void Start(std::function<void()> ask_safe_power) override { ask = std::move(ask_safe_power); }

    void SafePowerChanged(const SafePower state, const unsigned int watts) override {
        std::scoped_lock lock(mutex);
        if (states.empty() || states.back() != std::pair(state, watts)) {
            states.emplace_back(state, watts);
        }
        if (!asked) {
            asked = true;
            ask();
        }
    }

    void ShowLast() override { ++shown; }

    void Stop() noexcept override { stopped = true; }

    std::atomic<int> shown{};
    std::function<void()> ask;
    std::mutex mutex;
    std::vector<std::pair<SafePower, unsigned int>> states;
    bool asked{};
    std::atomic<bool> stopped{};
};

int RunMode(const wchar_t* mode, gtg::supervision::DriverEvents* events) {
    wchar_t path[32768]{};
    Require(GetModuleFileNameW(nullptr, path, 32768) != 0, "test executable path");
    Require(SetEnvironmentVariableW(L"GTG_SUPERVISION_TEST", mode) != FALSE, "test mode");
    const std::wstring name =
        L"Local\\GpuThermalGuard.TestDriverReset." + std::to_wstring(GetCurrentProcessId());
    gtg::supervision::SupervisorOptions options;
    options.singleton_name = name.c_str();
    options.watchdog_ms = 3'000;
    options.journal = false;
    options.driver_events = events;
    const int result = gtg::supervision::RunSupervisor(path, SW_HIDE, options);
    SetEnvironmentVariableW(L"GTG_SUPERVISION_TEST", nullptr);
    return result;
}

void TestSupervisorPassesDriverReset() {
    FakeEvents events;
    // The first Tray takes the reset, reports safe power and dies; the one that
    // replaces it must be told again, and ends it by restoring.
    Require(RunMode(L"reset", &events) == 0, "every Tray is told of a reset nobody released");
    Require(events.stopped, "the listener stops before the supervisor returns");
    const std::vector<std::pair<SafePower, unsigned int>> expected{
        {SafePower::Pending, 0},    {SafePower::Verified, 250}, {SafePower::Pending, 0},
        {SafePower::Verified, 250}, {SafePower::Released, 0},
    };
    std::scoped_lock lock(events.mutex);
    Require(events.states == expected,
            "a replaced Tray's safe power is unconfirmed until the new one has read it back");
    Require(events.shown == 1, "and a Tray that asks for the last event is heard, once");
}

void TestAlertOutlivesTheTray() {
    fake_log::Reset();
    Journal journal;
    Monitor monitor(Together(journal, 0));
    std::atomic<bool> up_while_stuck{false};
    std::atomic<bool> same_after{false};
    // The Tray hangs from its start; 3 s without a sign of life and it is
    // replaced, 2 s after that.
    std::thread reader([&] {
        (void)WaitFor(Primed);
        (void)fake_log::Write(fake_log::Driver(153, L"UCodeReset TDR occurred", UnixNowMs()));
        const HWND window = WaitForWindow(monitor.alert());
        up_while_stuck = window != nullptr;
        Sleep(4'000);
        same_after = window && IsWindow(window) && monitor.alert().Window() == window;
    });
    const int result = RunMode(L"hang", &monitor);
    reader.join();
    Require(result == 0, "a stuck Tray is replaced");
    Require(up_while_stuck, "the alert shows while the Tray is stuck");
    Require(same_after, "and stays up after the Tray was killed");
}

}  // namespace

std::vector<std::pair<std::string, std::function<void()>>> DrveventTests() {
    return {
        {"DriverEventClassify", TestDriverEventClassify},
        {"DriverEpisodes", TestDriverEpisodes},
        {"DriverHistory", TestDriverHistory},
        {"DriverViewerCommand", TestDriverViewerCommand},
        {"DriverAlertText", TestDriverAlertText},
        {"DriverResetController", TestDriverResetController},
        {"WorkingLimitCheck", TestWorkingLimitCheck},
        {"DriverWatcherLive", TestDriverWatcherLive},
        {"DriverWatcherCatchUp", TestDriverWatcherCatchUp},
        {"DriverWatcherRecovers", TestDriverWatcherRecovers},
        {"DriverLookup", TestDriverLookup},
        {"DriverSlowLog", TestDriverSlowLog},
        {"DriverLookupSystemLog", TestDriverLookupSystemLog},
        {"DriverWatcherSystemLog", TestDriverWatcherSystemLog},
        {"DriverAlertLayout", TestDriverAlertLayout},
        {"DriverAlertButtons", TestDriverAlertButtons},
        {"DriverAlertWindow", TestDriverAlertWindow},
        {"DriverMonitorOrder", TestDriverMonitorOrder},
        {"DriverMonitorSaysUnconfirmed", TestDriverMonitorSaysUnconfirmed},
        {"DriverMonitorAfterRestart", TestDriverMonitorAfterRestart},
        {"DriverMonitorReview", TestDriverMonitorReview},
        {"DriverMonitorShowLast", TestDriverMonitorShowLast},
        {"SupervisorPassesDriverReset", TestSupervisorPassesDriverReset},
        {"AlertOutlivesTheTray", TestAlertOutlivesTheTray},
    };
}
