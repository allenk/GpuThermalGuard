// The protection worker itself, on its own thread and its own 200 ms clock,
// against a card, a registry and a supervisor made of variables.
//
// The worker's source is compiled in unchanged; what it calls is in
// worker_stand_ins.hpp. No card is read or written and no registry value is
// touched, so this runs anywhere.
#include <windows.h>

#include <cstdint>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "protection/local_protection_worker.hpp"
#include "worker_stand_ins.hpp"

namespace {

using gtg::ApplyStatus;
using gtg::ProtectionConfig;
using gtg::ProtectionState;
using gtg::protection::LocalProtectionWorker;
using gtg::stand_ins::TheWorld;
using Restore = LocalProtectionWorker::PermittedRestore;

void Require(const bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

bool WaitFor(const std::function<bool()>& condition, const int milliseconds = 3'000) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(milliseconds);
    while (!condition()) {
        if (GetTickCount64() >= deadline) return false;
        Sleep(10);
    }
    return true;
}

// 350 W working, 250 W safe, 85 C, restored by hand. The card counts as cool
// after one second instead of thirty, and a jump in temperature is not read as
// a trend unless a test wants it to be.
ProtectionConfig Saved() {
    ProtectionConfig config;
    config.normal_power_w = 350;
    config.safe_power_w = 250;
    config.trigger_temperature_c = 85;
    config.recovery_stable_ms = 1'000;
    config.minimum_rise_c_per_s = 10'000.0;
    return config;
}

ProtectionConfig WithLimit(const int watts) {
    ProtectionConfig config = Saved();
    config.normal_power_w = watts;
    return config;
}

struct Rig {
    LocalProtectionWorker worker;

    explicit Rig(const ProtectionConfig& config = Saved()) {
        TheWorld().Reset();
        Require(worker.Start(config, {}), "the worker starts");
        const ProtectionState expected =
            gtg::IsMonitorOnly(config) ? ProtectionState::MonitorOnly : ProtectionState::Armed;
        Require(WaitFor([&] {
                    const auto now = worker.Snapshot();
                    return now.temperature_c.has_value() && now.state == expected;
                }),
                "the worker reads the card");
    }

    LocalProtectionWorker::ApplyCompletion Apply(const ProtectionConfig& config,
                                                 const std::int64_t trial_ms = 0) {
        Require(worker.RequestApply(config, trial_ms), "the request is taken");
        std::optional<LocalProtectionWorker::ApplyCompletion> completion;
        Require(WaitFor([&] { return (completion = worker.TakeApplyCompletion()).has_value(); }),
                "the request is answered");
        return *completion;
    }

    Restore AskToRestore() {
        Require(worker.RequestPermittedRestore(), "the restore request is taken");
        std::optional<Restore> outcome;
        Require(WaitFor([&] { return (outcome = worker.TakePermittedRestore()).has_value(); }),
                "the restore request is answered");
        return *outcome;
    }

    void Trip() {
        TheWorld().SetTemperature(90);
        Require(WaitFor([&] { return worker.Snapshot().safe_latched; }), "90 C trips");
    }

    void WaitUntilReady() {
        Require(WaitFor([&] { return worker.Snapshot().state == ProtectionState::ReadyToRestore; }),
                "the card counts as cool");
    }

    // Presses the reader's button on a card that is ready.
    void RestoreByHand() {
        WaitUntilReady();
        worker.RequestManualRestore();
        Require(WaitFor([&] { return !worker.Snapshot().safe_latched; }),
                "one press restores a card that is ready; now " +
                    std::string(gtg::ToString(worker.Snapshot().state)));
    }

    [[nodiscard]] bool Limit(const unsigned int watts, const int milliseconds = 3'000) {
        return WaitFor([&] { return TheWorld().LimitWatts() == watts; }, milliseconds);
    }
};

// --- A trial and its end ---------------------------------------------------------

void TestTrialEndsByTime() {
    Rig rig;
    const auto lower = rig.Apply(WithLimit(300), 1'000);
    Require(lower.result.status == ApplyStatus::Applied && lower.trial, "300 W is tried");
    Require(TheWorld().LimitWatts() == 300, "the card is at the limit being tried");
    Require(!TheWorld().Stored(), "a trial is never saved");
    Require(WaitFor([&] { return rig.worker.Snapshot().trial.has_value(); }), "it is reported");
    const auto trial = *rig.worker.Snapshot().trial;
    Require(
        trial.working_power_w == 300 && trial.saved_power_w == 350 && trial.remaining_ms <= 1'000,
        "with both limits and what is left");
    Require(rig.Limit(350), "the saved limit comes back by itself");
    Require(WaitFor([&] { return !rig.worker.Snapshot().trial; }), "and the trial is gone");

    const auto higher = rig.Apply(WithLimit(450), 600);
    Require(higher.result.status == ApplyStatus::Applied && TheWorld().LimitWatts() == 450,
            "450 W is tried");
    Require(rig.Limit(350), "a higher limit comes down again as well");
    Require(!TheWorld().Stored(), "nothing was saved in either");
    Require(rig.worker.Snapshot().state == ProtectionState::Armed, "and the guard is armed");
}

void TestTrialCalledOff() {
    Rig rig;
    (void)rig.Apply(WithLimit(450), 60'000);
    rig.worker.RequestTrialEnd();
    Require(rig.Limit(350, 1'000), "a trial can be called off");

    // Called off before it has even begun: it does not run its minute.
    Require(rig.worker.RequestApply(WithLimit(450), 60'000), "the request is taken");
    rig.worker.RequestTrialEnd();
    Require(WaitFor([&] { return rig.worker.TakeApplyCompletion().has_value(); }), "answered");
    Require(rig.Limit(350, 1'000), "and it ends at once");

    // An end asked for with no trial running is not kept for the next one.
    rig.worker.RequestTrialEnd();
    (void)rig.Apply(WithLimit(300), 60'000);
    Sleep(500);
    Require(TheWorld().LimitWatts() == 300, "an old end does not end a new trial");
}

void TestTrialReplaced() {
    Rig rig;
    (void)rig.Apply(WithLimit(300), 700);
    const auto first = rig.worker.Snapshot().trial;
    (void)rig.Apply(WithLimit(320), 60'000);
    Require(WaitFor([&] {
                const auto trial = rig.worker.Snapshot().trial;
                return trial && trial->working_power_w == 320 &&
                       (!first || trial->sequence != first->sequence);
            }),
            "a new trial replaces the one running");
    Sleep(900);
    Require(TheWorld().LimitWatts() == 320, "and the first one's end no longer counts");
    Require(rig.worker.Snapshot().trial->saved_power_w == 350,
            "it still lends from the saved limit");
}

void TestApplyEndsTrial() {
    Rig rig;
    (void)rig.Apply(WithLimit(450), 700);
    const auto applied = rig.Apply(WithLimit(400));
    Require(applied.result.status == ApplyStatus::Applied && !applied.trial,
            "Apply during a trial");
    Require(TheWorld().Stored() && TheWorld().Stored()->normal_power_w == 400, "is saved");
    Sleep(1'000);
    Require(TheWorld().LimitWatts() == 400, "and the trial's end does not undo it");
    Require(!rig.worker.Snapshot().trial, "there is no trial any more");
}

void TestTrialEndsWithTheWorker() {
    {
        Rig rig;
        (void)rig.Apply(WithLimit(450), 60'000);
        rig.worker.Stop();
        Require(TheWorld().LimitWatts() == 350, "closing GTG ends a trial");
    }
    {
        Rig rig;
        (void)rig.Apply(WithLimit(300), 60'000);
        rig.worker.Stop();
        Require(TheWorld().LimitWatts() == 350, "also one that lowered the card");
    }

    // GTG gone without a word during a trial, and started again.
    TheWorld().Reset();
    TheWorld().limit_mw = 450'000;
    LocalProtectionWorker again;
    Require(again.Start(Saved(), {}), "started again");
    Require(WaitFor([&] { return TheWorld().LimitWatts() == 350; }),
            "the next start lowers the card to the saved limit");
}

void TestTrialEndOnAWarmCard() {
    {
        // Raising is an Apply and waits for one's conditions.
        Rig rig;
        (void)rig.Apply(WithLimit(300), 60'000);
        TheWorld().SetTemperature(83);
        Sleep(400);
        rig.worker.RequestTrialEnd();
        Sleep(700);
        Require(TheWorld().LimitWatts() == 300, "a warm card is not raised");
        const auto waiting = rig.worker.Snapshot().trial;
        Require(waiting && waiting->remaining_ms == 0, "the trial is over and waiting");
        TheWorld().SetTemperature(60);
        Require(rig.Limit(350), "and it is raised once it is cooler");
    }
    {
        // Lowering takes power away: a warm card is the last to wait for.
        Rig rig;
        (void)rig.Apply(WithLimit(450), 60'000);
        TheWorld().SetTemperature(83);
        Sleep(400);
        rig.worker.RequestTrialEnd();
        Require(rig.Limit(350, 1'000), "a warm card is lowered at once");
    }
}

void TestTrialOnlyBorrowsTheLimit() {
    Rig rig;
    ProtectionConfig sly = WithLimit(400);
    sly.safe_power_w = 390;
    sly.trigger_temperature_c = 99;
    sly.auto_restore = true;
    (void)rig.Apply(sly, 60'000);
    rig.Trip();
    Require(TheWorld().LimitWatts() == 250, "the saved trigger and the saved safe power apply");
    TheWorld().SetTemperature(50);
    Sleep(1'600);
    Require(rig.worker.Snapshot().safe_latched, "and nothing restores the card by itself");
}

// --- A trip during a trial ---------------------------------------------------------

void TestTripEndsTrial() {
    Rig rig;
    (void)rig.Apply(WithLimit(450), 60'000);
    rig.Trip();
    Require(TheWorld().LimitWatts() == 250, "a trip writes safe power");
    Require(WaitFor([&] { return !rig.worker.Snapshot().trial; }), "and ends the trial");
    TheWorld().SetTemperature(50);
    rig.RestoreByHand();
    Require(rig.Limit(350), "a restore goes to the saved limit");
    Sleep(300);
    Require(TheWorld().WritesOf(450) == 1, "never to the one being tried");
}

void TestAutoRestoreAfterTrial() {
    ProtectionConfig config = Saved();
    config.auto_restore = true;
    Rig rig(config);
    (void)rig.Apply(WithLimit(450), 60'000);
    rig.Trip();
    TheWorld().SetTemperature(50);
    Require(rig.Limit(350, 4'000), "an automatic restore goes to the saved limit too");
    Require(TheWorld().WritesOf(450) == 1, "never to the one being tried");
}

void TestTripBeatsAChange() {
    Rig rig;
    TheWorld().SetTemperature(90);
    Require(rig.worker.RequestApply(WithLimit(450), 60'000), "asked for as the card gets hot");
    std::optional<LocalProtectionWorker::ApplyCompletion> completion;
    Require(WaitFor([&] { return (completion = rig.worker.TakeApplyCompletion()).has_value(); }),
            "answered");
    Require(completion->result.status == ApplyStatus::Rejected, "the trip wins");
    Require(rig.Limit(250) && TheWorld().WritesOf(450) == 0, "and the card is at safe power");
}

void TestMonitorOnlyTrial() {
    ProtectionConfig monitor = Saved();
    monitor.safe_power_w = 350;
    {
        Rig rig(monitor);
        ProtectionConfig higher = monitor;
        higher.normal_power_w = 450;
        (void)rig.Apply(higher, 700);
        Require(WaitFor([&] { return rig.worker.Snapshot().state == ProtectionState::Armed; }),
                "a trial above safe power has something to protect with");
        Require(rig.Limit(350) && WaitFor([&] {
                    return rig.worker.Snapshot().state == ProtectionState::MonitorOnly;
                }),
                "and its end is what was saved: monitoring only");
    }
    {
        Rig rig(monitor);
        ProtectionConfig higher = monitor;
        higher.normal_power_w = 450;
        (void)rig.Apply(higher, 60'000);
        Require(WaitFor([&] { return rig.worker.Snapshot().state == ProtectionState::Armed; }),
                "armed");
        rig.Trip();
        TheWorld().SetTemperature(50);
        rig.RestoreByHand();
        Require(WaitFor([&] {
                    const auto now = rig.worker.Snapshot();
                    return !now.safe_latched && now.state == ProtectionState::MonitorOnly;
                }),
                "a restore after a trip in it is back to monitoring only");
        Require(TheWorld().LimitWatts() == 350, "at the saved limit");
    }
}

// --- While the card is held --------------------------------------------------------

void TestChangesRefusedWhileHeld() {
    Rig rig;
    rig.Trip();
    const auto hot = rig.Apply(WithLimit(300), 60'000);
    Require(hot.result.status == ApplyStatus::Rejected, "no trial while the card is held");
    TheWorld().SetTemperature(50);
    rig.WaitUntilReady();
    Require(rig.Apply(WithLimit(300), 60'000).result.status == ApplyStatus::Rejected,
            "nor once it is ready to be restored");
    Require(rig.Apply(WithLimit(300)).result.status == ApplyStatus::Rejected,
            "and Apply is no way out of a hold either");
    Require(TheWorld().LimitWatts() == 250 && TheWorld().WritesOf(300) == 0, "nothing was written");
    rig.RestoreByHand();
    Require(rig.Limit(350), "restored");
    Sleep(500);
    Require(TheWorld().LimitWatts() == 350,
            "a request refused during a hold does not fire after it");
}

// The hold's own clock: from the first cool reading to ReadyToRestore, asked
// all through or left alone.
ULONGLONG CoolingTime(const bool pester) {
    Rig rig;
    rig.Trip();
    TheWorld().SetTemperature(50);
    const ULONGLONG from = GetTickCount64();
    while (rig.worker.Snapshot().state != ProtectionState::ReadyToRestore) {
        Require(GetTickCount64() - from < 5'000, "the card counts as cool in the end");

        if (pester) {
            (void)rig.worker.RequestApply(WithLimit(300), 60'000);
            (void)rig.worker.TakeApplyCompletion();
            (void)rig.worker.RequestPermittedRestore();
            // Restored here means the worker found it ready on this very tick,
            // which is the moment being measured.
            if (rig.worker.TakePermittedRestore() == Restore::Restored) break;
            rig.worker.RequestTrialEnd();
        }
        Sleep(10);
    }
    return GetTickCount64() - from;
}

void TestRequestsDoNotMoveTheRelease() {
    const ULONGLONG alone = CoolingTime(false);
    const ULONGLONG pestered = CoolingTime(true);
    const ULONGLONG apart = alone > pestered ? alone - pestered : pestered - alone;
    Require(apart <= 450, "the release came " + std::to_string(alone) + " ms after cooling, and " +
                              std::to_string(pestered) + " ms when asked all the time");
}

// The button wakes the worker at once, so a press may fall in the millisecond
// of the reading before it. Pressed as fast as this loop goes, many do.
void TestPressesWithinAMillisecond() {
    Rig rig;
    rig.Trip();
    TheWorld().Refuse({350});  // every press is tried, and the card stays held
    TheWorld().SetTemperature(50);
    rig.WaitUntilReady();

    const ULONGLONG until = GetTickCount64() + 500;
    while (GetTickCount64() < until) {
        rig.worker.RequestManualRestore();
        Require(rig.worker.Snapshot().state == ProtectionState::ReadyToRestore,
                "a press does not start the cooling time again");
    }
    Require(TheWorld().WritesOf(350) > 10, "the presses were tried");

    TheWorld().Refuse({});
    rig.RestoreByHand();
}

// A program that asks too early must not hand the automatic restore a new set
// of attempts at a card that does not take the limit.
void TestRefusedRestoreGivesNoAttempts() {
    ProtectionConfig config = Saved();
    config.auto_restore = true;
    Rig rig(config);
    rig.Trip();
    TheWorld().Refuse({350}, true);
    TheWorld().SetTemperature(50);
    Require(WaitFor([&] { return rig.worker.Snapshot().auto_restore_exhausted; }), "it gives up");

    TheWorld().SetTemperature(84);
    Require(WaitFor([&] { return rig.worker.Snapshot().state == ProtectionState::SafeLatched; }),
            "warm again, so not to be restored");
    Require(rig.AskToRestore() == Restore::Refused, "refused");
    Sleep(500);
    Require(rig.worker.Snapshot().auto_restore_exhausted, "and it has still given up");
}

void TestPermittedRestore() {
    Rig rig;
    Require(rig.AskToRestore() == Restore::Refused, "nothing is held");
    rig.Trip();
    Require(rig.AskToRestore() == Restore::Refused, "a hot card is not restored");
    TheWorld().SetTemperature(50);
    Require(rig.AskToRestore() == Restore::Refused, "nor one that has only just cooled");
    Require(TheWorld().LimitWatts() == 250, "it stays at safe power");
    rig.WaitUntilReady();
    Sleep(300);
    Require(rig.worker.Snapshot().safe_latched, "the refused ones did not fire on their own");
    Require(rig.AskToRestore() == Restore::Restored, "once it has cooled, it is");
    Require(TheWorld().LimitWatts() == 350 && !TheWorld().SafeLatch(), "to the saved limit");

    rig.Trip();
    TheWorld().SetTemperature(50);
    rig.WaitUntilReady();
    TheWorld().SetTemperature(std::nullopt);
    Sleep(300);
    Require(rig.AskToRestore() == Restore::Refused, "without a reading it is not");

    Rig failing;
    failing.Trip();
    TheWorld().SetTemperature(50);
    failing.WaitUntilReady();
    TheWorld().Refuse({350});
    Require(failing.AskToRestore() == Restore::WriteFailed, "a write that fails is said to fail");
    Require(failing.worker.Snapshot().safe_latched && TheWorld().LimitWatts() == 250,
            "and the card stays held");
}

void TestDriverResetIsTheReadersToRelease() {
    Rig rig;
    TheWorld().driver_reset.store(true);
    SetEvent(TheWorld().driver_reset_event);
    Require(WaitFor([&] { return rig.worker.Snapshot().driver_reset_latched; }), "a reset is held");
    rig.WaitUntilReady();
    Require(rig.AskToRestore() == Restore::Refused, "a program does not release it");
    Require(TheWorld().LimitWatts() == 250, "it stays at safe power");
    rig.RestoreByHand();
    Require(rig.Limit(350), "the reader does");
}

// --- A card that does not take the limit ----------------------------------------------

void TestTrialWriteFails() {
    {
        Rig rig;
        TheWorld().Refuse({300});
        const auto failed = rig.Apply(WithLimit(300), 60'000);
        Require(failed.result.status == ApplyStatus::WriteFailed && failed.result.safe_verified,
                "a limit the card does not take");
        Require(rig.Limit(250) && WaitFor([&] { return rig.worker.Snapshot().safe_latched; }),
                "puts it at safe power, held");
        Require(!rig.worker.Snapshot().trial, "there is no trial");
        rig.RestoreByHand();
        Require(rig.Limit(350), "and a restore goes to the saved limit");
    }
    {
        Rig rig;
        (void)rig.Apply(WithLimit(450), 60'000);
        TheWorld().Refuse({350});
        rig.worker.RequestTrialEnd();
        Require(rig.Limit(250) && WaitFor([&] { return rig.worker.Snapshot().safe_latched; }),
                "a saved limit that does not come back puts the card at safe power, held");
        Require(TheWorld().SafeLatch(), "also across a restart");
        TheWorld().Refuse({});
        rig.WaitUntilReady();
        Require(rig.AskToRestore() == Restore::Restored && TheWorld().LimitWatts() == 350,
                "until it is restored");
    }
}

}  // namespace

int main(const int argc, char** argv) {
    const std::vector<std::pair<std::string, std::function<void()>>> tests{
        {"TrialEndsByTime", TestTrialEndsByTime},
        {"TrialCalledOff", TestTrialCalledOff},
        {"TrialReplaced", TestTrialReplaced},
        {"ApplyEndsTrial", TestApplyEndsTrial},
        {"TrialEndsWithTheWorker", TestTrialEndsWithTheWorker},
        {"TrialEndOnAWarmCard", TestTrialEndOnAWarmCard},
        {"TrialOnlyBorrowsTheLimit", TestTrialOnlyBorrowsTheLimit},
        {"TripEndsTrial", TestTripEndsTrial},
        {"AutoRestoreAfterTrial", TestAutoRestoreAfterTrial},
        {"TripBeatsAChange", TestTripBeatsAChange},
        {"MonitorOnlyTrial", TestMonitorOnlyTrial},
        {"ChangesRefusedWhileHeld", TestChangesRefusedWhileHeld},
        {"RequestsDoNotMoveTheRelease", TestRequestsDoNotMoveTheRelease},
        {"PressesWithinAMillisecond", TestPressesWithinAMillisecond},
        {"RefusedRestoreGivesNoAttempts", TestRefusedRestoreGivesNoAttempts},
        {"PermittedRestore", TestPermittedRestore},
        {"DriverResetIsTheReadersToRelease", TestDriverResetIsTheReadersToRelease},
        {"TrialWriteFails", TestTrialWriteFails},
    };
    const std::string only = argc == 2 ? argv[1] : "";
    int failures = 0;
    int run = 0;
    for (const auto& [name, test] : tests) {
        if (!only.empty() && name.find(only) == std::string::npos) continue;
        ++run;
        try {
            test();
            std::cout << "[PASS] " << name << '\n' << std::flush;
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[FAIL] " << name << ": " << error.what() << '\n';
        }
    }
    std::cout << run - failures << "/" << run << " tests passed\n";
    return run > 0 && failures == 0 ? 0 : 1;
}
