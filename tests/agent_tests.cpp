// Agents on GTG's side: the request's bytes, what is allowed when, the pipe,
// the answers, and a stand-in Tray that runs the real protection worker.
//
// The card, the registry and the supervisor are variables
// (worker_stand_ins.hpp). The pipe has a name of this process's own and belongs
// to the user, since naming Administrators needs administrator rights.
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "agent/guide.hpp"
#include "agent/journal.hpp"
#include "agent/json_out.hpp"
#include "agent/policy.hpp"
#include "agent/protocol.hpp"
#include "agent/server.hpp"
#include "hostlog/frame.hpp"
#include "mcp/pipe_client.hpp"
#include "mcp/setup.hpp"
#include "protection/local_protection_worker.hpp"
#include "tray/agent_access.hpp"
#include "tray/agent_answers.hpp"
#include "tray/agent_guide.hpp"
#include "update/json.hpp"
#include "update/manifest.hpp"
#include "worker_stand_ins.hpp"

namespace {

using gtg::ProtectionConfig;
using gtg::ProtectionState;
using gtg::TripReason;
using gtg::protection::LocalProtectionWorker;
using gtg::stand_ins::TheWorld;
using gtg::tray::AgentAccess;
using gtg::tray::AgentDesk;
using namespace gtg::agent;
namespace answers = gtg::tray::agent_answers;
namespace mcp = gtg::mcp;
namespace reader = gtg::update::json;

void Require(const bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

bool WaitFor(const std::function<bool()>& condition, const int milliseconds = 3'000) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(milliseconds);
    while (!condition()) {
        if (GetTickCount64() >= deadline) return false;
        Sleep(5);
    }
    return true;
}

ProtectionConfig Saved() {
    ProtectionConfig config;
    config.normal_power_w = 350;
    config.safe_power_w = 250;
    config.trigger_temperature_c = 85;
    config.recovery_stable_ms = 1'000;
    config.minimum_rise_c_per_s = 10'000.0;
    return config;
}

Request Ask(const Operation operation) {
    Request request;
    request.operation = operation;
    return request;
}

Request TryFor(const std::uint32_t watts, const std::uint32_t seconds = 60) {
    Request request = Ask(Operation::Try);
    request.fields = field::kWorkingLimit | field::kSeconds;
    request.working_limit_w = watts;
    request.seconds = seconds;
    return request;
}

Request ApplyLimit(const std::uint32_t watts) {
    Request request = Ask(Operation::Apply);
    request.fields = field::kWorkingLimit;
    request.working_limit_w = watts;
    return request;
}

Permissions Everything() {
    return {true, true, true, true, 150, 600};
}

// --- The request's bytes ---------------------------------------------------------------

ParsedRequest Parse(const Request& request, const std::size_t length = sizeof(Request)) {
    std::array<std::byte, sizeof(Request) + 8> bytes{};
    std::memcpy(bytes.data(), &request, sizeof(request));
    return ParseRequest(std::span(bytes).first(length));
}

void TestRequestBytes() {
    for (const Operation plain : {Operation::Status, Operation::TopApps, Operation::Hosts,
                                  Operation::Events, Operation::Revert, Operation::Restore}) {
        Require(Parse(Ask(plain)).request == Ask(plain), "a plain request is one");
        Request with_value = Ask(plain);
        with_value.fields = field::kWorkingLimit;
        with_value.working_limit_w = 300;
        Require(!Parse(with_value).request, "a value it does not take is refused");
    }
    Require(Parse(TryFor(300)).request.has_value(), "a trial");
    Require(Parse(ApplyLimit(300)).request.has_value(), "an Apply");

    for (std::size_t length = 0; length < sizeof(Request) + 8; ++length) {
        if (length == sizeof(Request)) continue;
        Require(!Parse(TryFor(300), length).request, "any other length is refused");
    }

    const auto refused = [](const std::function<void(Request&)>& change, const Request& from,
                            const std::string& what) {
        Request request = from;
        change(request);
        Require(!Parse(request).request, what);
    };
    refused([](Request& r) { r.magic ^= 1; }, TryFor(300), "another magic");
    for (const int unknown : {0, 9, 200}) {
        Request request = Ask(static_cast<Operation>(unknown));
        const ParsedRequest parsed = Parse(request);
        Require(!parsed.request && parsed.error == Result::Unsupported,
                "an operation this GTG does not know is told apart from nonsense");
    }
    refused([](Request& r) { r.fields |= 1U << 5; }, TryFor(300), "an unknown field");
    refused([](Request& r) { r.fields = field::kWorkingLimit; }, TryFor(300, 0),
            "a trial without a time");
    refused([](Request& r) { r.seconds = 59; }, TryFor(300), "a trial under a minute");
    refused([](Request& r) { r.seconds = 3'601; }, TryFor(300), "a trial over an hour");
    refused([](Request& r) { r.working_limit_w = 0; }, TryFor(300), "0 W");
    refused([](Request& r) { r.working_limit_w = 0xFFFF'FFFF; }, TryFor(300), "4 GW");
    refused([](Request& r) { r.safe_power_w = 1; }, TryFor(300), "a value without its flag");
    refused(
        [](Request& r) {
            r.fields = 0;
            r.working_limit_w = 0;
        },
        ApplyLimit(300), "an Apply of nothing");
    refused(
        [](Request& r) {
            r.fields |= field::kAutoRestore;
            r.auto_restore = 2;
        },
        ApplyLimit(300), "Auto Restore 2");
    refused(
        [](Request& r) {
            r.seconds = 60;
            r.fields |= field::kSeconds;
        },
        ApplyLimit(300), "an Apply with a time");

    // Another version is told apart by the first eight bytes, whatever length
    // its requests have.
    Request later = Ask(static_cast<Operation>(40));
    later.version = 2;
    for (std::size_t length = 8; length <= sizeof(Request) + 8; ++length) {
        Require(Parse(later, length).error == Result::WrongVersion,
                std::format("version 2 in {} bytes", length));
    }
    Require(Parse(later, 7).error == Result::Malformed, "with less than that nothing is known");
    Require(Parse(Ask(Operation::Status), sizeof(Request) + 8).error == Result::Malformed,
            "a longer request of this version is not one");
}

// --- What is allowed, and when ------------------------------------------------------------

Situation Calm() {
    Situation now;
    now.worker_ready = true;
    now.state = ProtectionState::Armed;
    now.temperature_c = 50;
    now.saved = Saved();
    now.card.minimum_mw = 150'000;
    now.card.maximum_mw = 600'000;
    now.card.slowdown_c = 95;
    return now;
}

Request ChangeOf(const std::uint32_t flag, const std::uint32_t value) {
    Request request = Ask(Operation::Apply);
    request.fields = flag;
    if (flag == field::kSafePower) request.safe_power_w = value;
    if (flag == field::kTrigger) request.trigger_c = value;
    if (flag == field::kAutoRestore) request.auto_restore = value;
    return request;
}

void TestPermissions() {
    const std::vector<std::pair<Request, bool Permissions::*>> needs{
        {Ask(Operation::Status), &Permissions::read},
        {Ask(Operation::TopApps), &Permissions::read},
        {Ask(Operation::Hosts), &Permissions::read},
        {Ask(Operation::Events), &Permissions::read},
        {TryFor(300), &Permissions::tune},
        {ApplyLimit(300), &Permissions::tune},
        {Ask(Operation::Revert), &Permissions::tune},
        {ChangeOf(field::kSafePower, 200), &Permissions::protect},
        {ChangeOf(field::kTrigger, 80), &Permissions::protect},
        {ChangeOf(field::kAutoRestore, 1), &Permissions::protect},
        {Ask(Operation::Restore), &Permissions::release},
    };
    for (const auto& [request, needed] : needs) {
        const std::string name = std::to_string(static_cast<int>(request.operation));
        Permissions all_but = Everything();
        all_but.*needed = false;
        const Decision without = Decide(request, all_but, Calm());
        Require(without.step == Step::Refuse && without.code == "not_permitted",
                "operation " + name + " needs its permission");

        Permissions only{};
        only.*needed = true;
        only.minimum_w = 150;
        only.maximum_w = 600;
        Require(Decide(request, only, Calm()).code != "not_permitted",
                "operation " + name + " needs no other");
        Require(Decide(request, {}, Calm()).code == "not_permitted",
                "operation " + name + " with nothing allowed");
    }

    // The two halves of one Apply are asked for separately.
    Request both = ApplyLimit(300);
    both.fields |= field::kTrigger;
    both.trigger_c = 80;
    Permissions tune_only = Everything();
    tune_only.protect = false;
    Require(Decide(both, tune_only, Calm()).code == "not_permitted", "tuning is not protecting");
}

void TestRange() {
    Permissions allowed = Everything();
    allowed.minimum_w = 250;
    allowed.maximum_w = 450;
    Situation now = Calm();
    now.saved.safe_power_w = 200;
    Require(Decide(TryFor(250), allowed, now).step == Step::Try, "the lowest allowed");
    Require(Decide(TryFor(450), allowed, now).step == Step::Try, "the highest allowed");
    Require(Decide(TryFor(249), allowed, now).code == "outside_range", "below the range");
    Require(Decide(ApplyLimit(451), allowed, now).code == "outside_range", "above the range");

    // A range that was never set allows nothing, not everything.
    allowed.minimum_w = 0;
    allowed.maximum_w = 0;
    Require(Decide(TryFor(300), allowed, now).code == "outside_range", "without a range, nothing");
    Require(Decide(ApplyLimit(300), allowed, now).code == "outside_range", "also to save");
}

// The same request gets the same answer from the window's check and from an
// agent's, for every kind of wrong setting.
void TestSameCheckAsTheWindow() {
    const auto card = Calm().card;

    struct Case {
        int limit, safe, trigger;
        gtg::SettingsProblem problem;
        std::string code;
    };

    const std::vector<Case> cases{
        {300, 250, 85, gtg::SettingsProblem::None, ""},
        {300, 301, 85, gtg::SettingsProblem::Invalid, "invalid"},
        {300, 250, 39, gtg::SettingsProblem::Invalid, "invalid"},
        {300, 149, 85, gtg::SettingsProblem::PowerOutsideCard, "outside_card"},
        {601, 250, 85, gtg::SettingsProblem::PowerOutsideCard, "outside_card"},
        {300, 250, 95, gtg::SettingsProblem::TriggerNotBelowSlowdown, "trigger_not_below_slowdown"},
        {300, 250, 94, gtg::SettingsProblem::None, ""},
    };
    Permissions allowed = Everything();
    allowed.maximum_w = 1'000;
    for (const Case& c : cases) {
        ProtectionConfig wanted = Saved();
        wanted.normal_power_w = c.limit;
        wanted.safe_power_w = c.safe;
        wanted.trigger_temperature_c = c.trigger;
        Require(gtg::CheckSettings(wanted, card).problem == c.problem, "the window's answer");

        Request request = Ask(Operation::Apply);
        request.fields = field::kWorkingLimit | field::kSafePower | field::kTrigger;
        request.working_limit_w = static_cast<std::uint32_t>(c.limit);
        request.safe_power_w = static_cast<std::uint32_t>(c.safe);
        request.trigger_c = static_cast<std::uint32_t>(c.trigger);
        const Decision decision = Decide(request, allowed, Calm());
        Require(decision.code == c.code, "an agent's answer: " + decision.code);
        Require((decision.step == Step::Apply) == c.code.empty(), "and only then is it applied");
    }
}

void TestWhileHeld() {
    const std::vector<Request> changes{TryFor(300), ApplyLimit(300), ChangeOf(field::kTrigger, 94),
                                       ChangeOf(field::kAutoRestore, 1)};
    Situation held = Calm();
    held.held = true;
    held.temperature_c = 60;
    for (const ProtectionState state :
         {ProtectionState::SafeLatched, ProtectionState::ReadyToRestore,
          ProtectionState::GpuUnavailable, ProtectionState::Fault}) {
        held.state = state;
        for (const Request& change : changes) {
            Require(Decide(change, Everything(), held).code == "held", "no change while held");
        }
        held.before_agent = Saved();
        Require(Decide(Ask(Operation::Revert), Everything(), held).code == "held",
                "a revert is a change too");
        const Decision restore = Decide(Ask(Operation::Restore), Everything(), held);
        Require((restore.step == Step::Restore) == (state == ProtectionState::ReadyToRestore),
                "restored only once it is ready");
    }
    held.state = ProtectionState::SafeLatched;
    Require(Decide(Ask(Operation::Restore), Everything(), held).code == "not_cool_yet",
            "and before that it says what is missing");

    // A driver reset is the person's to release, whatever is ticked.
    held.held_for_driver_reset = true;
    for (const ProtectionState state :
         {ProtectionState::SafeLatched, ProtectionState::ReadyToRestore}) {
        held.state = state;
        Require(Decide(Ask(Operation::Restore), Everything(), held).code == "driver_reset",
                "a hold after a driver reset");
    }
    Require(Decide(Ask(Operation::Restore), Everything(), Calm()).code == "nothing_held",
            "nothing to restore");
}

void TestWhenItCannot() {
    const std::vector<Request> changes{TryFor(300), ApplyLimit(300), Ask(Operation::Restore)};
    const auto all_say = [&](const Situation& now, const std::string& code) {
        for (const Request& change : changes) {
            const Decision decision = Decide(change, Everything(), now);
            Require(decision.step == Step::Refuse && decision.code == code,
                    code + " was answered " + decision.code);
        }
    };
    Situation now = Calm();
    now.service_owns = true;
    all_say(now, "service_mode");
    Require(Decide(Ask(Operation::Status), Everything(), now).step == Step::Answer,
            "it can still be read");
    now = Calm();
    now.card.present = false;
    all_say(now, "no_gpu");
    now = Calm();
    now.worker_ready = false;
    all_say(now, "not_ready");
    now = Calm();
    now.state = ProtectionState::GpuUnavailable;
    all_say(now, "gpu_unavailable");
    now.state = ProtectionState::Fault;
    all_say(now, "fault");

    now = Calm();
    now.state = ProtectionState::PreTrip;
    Require(Decide(TryFor(300), Everything(), now).code == "near_trigger", "near the trigger");
    now = Calm();
    now.temperature_c = 82;
    Require(Decide(TryFor(300), Everything(), now).code == "near_trigger", "inside the band");
    now.temperature_c = 70;
    Require(Decide(ChangeOf(field::kTrigger, 72), Everything(), now).code == "near_trigger",
            "inside the band of the trigger asked for");

    now = Calm();
    now.change_running = true;
    Require(Decide(TryFor(300), Everything(), now).code == "busy", "one change at a time");
    now = Calm();
    now.since_change_ms = 1'999;
    Require(Decide(TryFor(300), Everything(), now).code == "too_soon", "not one after another");
    now.since_change_ms = 2'000;
    Require(Decide(TryFor(300), Everything(), now).step == Step::Try, "after two seconds, yes");

    now = Calm();
    now.settled = false;
    Require(Decide(TryFor(300), Everything(), now).code == "nothing_saved",
            "a trial needs a saved limit to come back to");
    Require(Decide(ApplyLimit(300), Everything(), now).step == Step::Apply, "an Apply does not");
}

void TestStopsProtection() {
    Permissions tune_only = Everything();
    tune_only.protect = false;
    Require(Decide(TryFor(250), tune_only, Calm()).code == "would_stop_protection",
            "tuning alone does not switch the guard off");
    Require(Decide(ApplyLimit(250), tune_only, Calm()).code == "would_stop_protection",
            "nor does saving");
    const Decision allowed = Decide(ApplyLimit(250), Everything(), Calm());
    Require(allowed.step == Step::Apply && allowed.stops_protection, "allowed to, it says so");

    Situation watching = Calm();
    watching.state = ProtectionState::MonitorOnly;
    watching.saved.safe_power_w = 350;
    const Decision up = Decide(TryFor(400), tune_only, watching);
    Require(up.step == Step::Try && !up.stops_protection, "a watching guard can be tuned");
}

void TestRevert() {
    Situation now = Calm();
    Require(Decide(Ask(Operation::Revert), Everything(), now).code == "nothing_to_revert",
            "nothing to revert");
    now.trial_running = true;
    now.since_change_ms = 0;
    Require(Decide(Ask(Operation::Revert), Everything(), now).step == Step::EndTrial,
            "a trial can be ended at once");

    now = Calm();
    now.saved.normal_power_w = 300;
    now.before_agent = Saved();
    Permissions allowed = Everything();
    allowed.minimum_w = 280;
    allowed.maximum_w = 320;
    const Decision back = Decide(Ask(Operation::Revert), allowed, now);
    Require(back.step == Step::Apply && back.puts_back && back.config.normal_power_w == 350,
            "the person's own limit may be outside the range they gave");

    now.saved.trigger_temperature_c = 90;
    allowed.protect = false;
    Require(Decide(Ask(Operation::Revert), allowed, now).code == "not_permitted",
            "putting back the trigger changes protection");
}

void TestWhileGtgIsUpdated() {
    const std::vector<Request> changes{TryFor(300), ApplyLimit(300), Ask(Operation::Revert),
                                       Ask(Operation::Restore)};
    // Handed over: GTG is about to exit, and nothing may begin.
    Situation now = Calm();
    now.trial_running = true;
    now.held = false;
    now.update = UpdateStep::HandedOver;
    for (const Request& change : changes) {
        const Decision decision = Decide(change, Everything(), now);
        Require(decision.step == Step::Refuse && decision.code == "updating",
                "handed over, and yet " + decision.code);
    }
    Require(Decide(Ask(Operation::Status), Everything(), now).step == Step::Answer,
            "until then it can be read");

    // Waiting: the running trial keeps its time, but nothing takes its place.
    now.update = UpdateStep::Waiting;
    Require(Decide(TryFor(320), Everything(), now).code == "update_waiting",
            "no chain of trials in front of an update");
    Require(Decide(Ask(Operation::Revert), Everything(), now).step == Step::EndTrial,
            "it can be ended");
    now.trial_running = false;
    Require(Decide(TryFor(320), Everything(), now).step == Step::Try,
            "an update that waits for something else does not stop a trial");
    Require(Decide(ApplyLimit(320), Everything(), now).step == Step::Apply, "nor an Apply");
    now.trial_running = true;
    now.update = UpdateStep::None;
    Require(Decide(TryFor(320), Everything(), now).step == Step::Try,
            "without an update, one trial replaces another");
}

// --- The pipe -----------------------------------------------------------------------------

std::wstring PipeName(const std::wstring_view what) {
    static std::atomic<int> number{0};
    return std::format(LR"(\\.\pipe\gtg-agent-test-{}-{}-{})", GetCurrentProcessId(), what,
                       ++number);
}

Server::Options TestPipe(const std::wstring_view what) {
    Server::Options options;
    options.pipe = PipeName(what);
    options.administrators_own = false;
    options.client_deadline_ms = 300;
    return options;
}

// A server whose requests are answered by a function, on this process's own
// thread, as the UI would.
class Echo {
public:
    Echo(Server::Options options, std::function<Answer(const gtg::agent::Ask&)> answer)
        : name_(options.pipe), answer_(std::move(answer)) {
        unsigned long error = 0;
        Require(server_.Start(std::move(options), error),
                "the pipe opens (" + std::to_string(error) + ")");
        thread_ = std::thread([this] {
            while (!stop_.load()) {
                while (auto ask = server_.Take()) {
                    ++taken_;
                    server_.Reply(ask->id, answer_(*ask));
                }
                Sleep(2);
            }
        });
    }

    ~Echo() {
        stop_.store(true);
        thread_.join();
        server_.Stop();
    }

    [[nodiscard]] mcp::PipeReply Send(const Request& request) const {
        return mcp::AskGtg(request, {name_, false});
    }

    [[nodiscard]] HANDLE Open() const {
        constexpr DWORD kAccess = (FILE_GENERIC_READ | FILE_GENERIC_WRITE) &
                                  ~static_cast<DWORD>(FILE_CREATE_PIPE_INSTANCE);
        for (int attempt = 0; attempt < 200; ++attempt) {
            const HANDLE pipe =
                CreateFileW(name_.c_str(), kAccess, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (pipe != INVALID_HANDLE_VALUE) return pipe;
            Sleep(5);
        }
        throw std::runtime_error("a client can connect");
    }

    [[nodiscard]] int Taken() const { return taken_.load(); }

private:
    std::wstring name_;
    std::function<Answer(const gtg::agent::Ask&)> answer_;
    Server server_;
    std::atomic<bool> stop_{false};
    std::atomic<int> taken_{0};
    std::thread thread_;
};

void TestPipeAnswers() {
    std::string body = "{}";
    Caller seen;
    Echo echo(TestPipe(L"answers"), [&](const gtg::agent::Ask& ask) {
        seen = ask.caller;
        return Answer{ask.request.operation == Operation::Status ? Result::Ok : Result::Refused,
                      body};
    });
    auto reply = echo.Send(Ask(Operation::Status));
    Require(reply.status == mcp::PipeReply::Status::Answered && reply.result == Result::Ok &&
                reply.json == "{}",
            std::format("a request is answered: status {} result {} error {} json {}",
                        static_cast<int>(reply.status), static_cast<int>(reply.result), reply.error,
                        reply.json));
    Require(seen.pid == GetCurrentProcessId() && !seen.image.empty(), "and who asked is known");
    Require(echo.Send(TryFor(300)).result == Result::Refused, "a refusal is one");

    // Many, one after another, on the same four places.
    for (int i = 0; i < 100; ++i) {
        Require(echo.Send(Ask(Operation::Events)).status == mcp::PipeReply::Status::Answered,
                "request " + std::to_string(i));
    }

    body.assign(kMaxReplyBytes, 'x');
    reply = echo.Send(Ask(Operation::Status));
    Require(reply.json.size() == kMaxReplyBytes, "64 KiB is the largest answer");
    body.push_back('x');
    reply = echo.Send(Ask(Operation::Status));
    Require(reply.result == Result::Failed && reply.json.empty(), "a larger one is not sent");
}

// Somebody connects the moment the pipe exists, before its thread listens.
void TestClientBeforeTheThread() {
    for (int i = 0; i < 100; ++i) {
        Echo echo(TestPipe(L"early"),
                  [](const gtg::agent::Ask&) { return Answer{Result::Ok, "{}"}; });
        const auto reply = echo.Send(Ask(Operation::Status));
        Require(reply.result == Result::Ok,
                std::format("round {}: status {} error {}", i, static_cast<int>(reply.status),
                            reply.error));
    }
}

void TestManyClientsAtOnce() {
    Echo echo(TestPipe(L"many"), [](const gtg::agent::Ask&) { return Answer{Result::Ok, "{}"}; });
    std::atomic<int> answered{0};
    std::vector<std::thread> clients;
    for (int i = 0; i < 12; ++i) {
        clients.emplace_back([&] {
            for (int n = 0; n < 10; ++n) {
                if (echo.Send(Ask(Operation::Status)).result == Result::Ok) ++answered;
            }
        });
    }
    for (std::thread& client : clients)
        client.join();
    Require(answered == 120, std::to_string(answered.load()) + " of 120 were answered");
}

void TestSilentClients() {
    Echo echo(TestPipe(L"silent"),
              [](const gtg::agent::Ask&) { return Answer{Result::Ok, std::string(60'000, 'x')}; });
    // Every place taken by somebody who says nothing.
    std::vector<HANDLE> silent;
    for (int i = 0; i < 4; ++i)
        silent.push_back(echo.Open());
    const ULONGLONG from = GetTickCount64();
    Require(echo.Send(Ask(Operation::Status)).result == Result::Ok, "the next one is served");
    Require(GetTickCount64() - from < 1'500, "once a silent one's time is up");
    for (const HANDLE pipe : silent)
        CloseHandle(pipe);

    // And by somebody who asks and never reads the answer.
    std::vector<HANDLE> deaf;
    for (int i = 0; i < 4; ++i) {
        deaf.push_back(echo.Open());
        const Request request = Ask(Operation::Status);
        DWORD written = 0;
        Require(WriteFile(deaf.back(), &request, sizeof(request), &written, nullptr) != FALSE,
                "it asks");
    }
    Require(echo.Send(Ask(Operation::Status)).result == Result::Ok, "the next one is served");
    for (const HANDLE pipe : deaf)
        CloseHandle(pipe);
    Require(echo.Send(Ask(Operation::Status)).result == Result::Ok, "and so is the one after");
}

void TestGarbage() {
    Echo echo(TestPipe(L"garbage"),
              [](const gtg::agent::Ask&) { return Answer{Result::Ok, "{}"}; });
    // What comes back, or nothing when the client is disconnected.
    const auto send = [&](const std::vector<std::byte>& bytes) -> std::optional<Result> {
        const HANDLE pipe = echo.Open();
        DWORD count = 0;
        ReplyHeader header;
        const bool answered = WriteFile(pipe, bytes.data(), static_cast<DWORD>(bytes.size()),
                                        &count, nullptr) != FALSE &&
                              ReadFile(pipe, &header, sizeof(header), &count, nullptr) != FALSE;
        CloseHandle(pipe);
        if (!answered) return std::nullopt;
        Require(count == sizeof(header) && header.length == 0, "a header and nothing else");
        return header.result;
    };
    Require(send(std::vector<std::byte>(1)) == Result::Malformed, "one byte");
    Require(send(std::vector<std::byte>(32)) == Result::Malformed, "32 zeros");
    Require(send(std::vector<std::byte>(33)) == Result::Malformed, "one byte too many");
    Require(!send(std::vector<std::byte>(50'000, std::byte{0x47})), "50 KB are not even read");
    Request other = Ask(Operation::Status);
    other.version = 7;
    std::vector<std::byte> bytes(sizeof(other));
    std::memcpy(bytes.data(), &other, sizeof(other));
    Require(send(bytes) == Result::WrongVersion, "another version");
    for (const std::size_t length : {40, 64, 4'000}) {
        bytes.resize(length);
        Require(send(bytes) == Result::WrongVersion,
                std::format("another version in {} bytes", length));
    }
    other = Ask(static_cast<Operation>(40));
    bytes.assign(sizeof(other), std::byte{});
    std::memcpy(bytes.data(), &other, sizeof(other));
    Require(send(bytes) == Result::Unsupported, "an operation of a later GTG");
    Require(echo.Taken() == 0, "none of it reached the window");
    Require(echo.Send(Ask(Operation::Status)).result == Result::Ok, "and the pipe still works");
}

void TestNobodyAnswers() {
    Server::Options options = TestPipe(L"late");
    options.answer_deadline_ms = 200;
    Server server;
    unsigned long error = 0;
    Require(server.Start(options, error), "the pipe opens");
    const auto reply = mcp::AskGtg(TryFor(300), {options.pipe, false});
    Require(reply.result == Result::TimedOut, "a busy window times out");
    Require(!server.Take(), "and the request never fires later");

    // One that was taken and is answered too late.
    std::thread client([&] { (void)mcp::AskGtg(TryFor(300), {options.pipe, false}); });
    std::optional<gtg::agent::Ask> ask;
    Require(WaitFor([&] { return (ask = server.Take()).has_value(); }), "taken");
    client.join();
    server.Reply(ask->id, {Result::Ok, "{}"});
    Require(mcp::AskGtg(TryFor(300), {options.pipe, false}).result == Result::TimedOut,
            "its answer goes to nobody else");

    // Closing GTG while somebody waits.
    std::optional<mcp::PipeReply> last;
    std::thread waiting([&] { last = mcp::AskGtg(TryFor(300), {options.pipe, false}); });
    Require(WaitFor([&] { return server.Take().has_value(); }), "asked");
    server.Stop();
    waiting.join();
    Require(last->status == mcp::PipeReply::Status::NoAnswer && last->sent,
            "a client is told that it may have been done");
    Require(mcp::AskGtg(TryFor(300), {options.pipe, false}).status ==
                mcp::PipeReply::Status::NotRunning,
            "and the next one that nobody is there");
}

void TestWhoMayConnect() {
    const std::wstring sid = CurrentUserSid();
    Require(sid.starts_with(L"S-1-5-"), "this user has a SID");
    const std::wstring real = PipeSecurity(sid, true, 4);
    Require(real == L"O:BAD:P(A;;0x12019b;;;" + sid + L")(A;;GA;;;BA)(A;;GA;;;SY)",
            "GTG's pipe belongs to Administrators, and the user may not add to it");

    // The name is taken: GTG does not become a second owner of it.
    Server::Options options = TestPipe(L"taken");
    options.instances = 1;
    Server first;
    Server second;
    unsigned long error = 0;
    Require(first.Start(options, error), "the first opens it");
    Require(!second.Start(options, error) && error != 0, "the second does not");
    Require(!second.Running(), "and does not claim to run");

    // Also when whoever holds it would let others add to it.
    Server::Options open = TestPipe(L"open");
    const HANDLE holder = CreateNamedPipeW(
        open.pipe.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES, 0, 0, 0, nullptr);
    Require(holder != INVALID_HANDLE_VALUE, "somebody was there first");
    Require(!second.Start(open, error), "GTG does not share a name");
    CloseHandle(holder);

    // With one place the user cannot add an instance to this one either.
    const HANDLE impostor =
        CreateNamedPipeW(options.pipe.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_WAIT,
                         PIPE_UNLIMITED_INSTANCES, 0, 0, 0, nullptr);
    Require(impostor == INVALID_HANDLE_VALUE, "nobody else can answer on it");

    // A pipe under GTG's name that Administrators do not own is not GTG's.
    Require(mcp::AskGtg(Ask(Operation::Status), {options.pipe, true}).status ==
                mcp::PipeReply::Status::NotGtg,
            "a pipe the user made is not believed");
}

// Whoever holds the other end learns who asks and cannot act as them.
void TestAskerIsNotImpersonated() {
    const std::wstring name = PipeName(L"curious");
    const HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX,
                                         PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1,
                                         4'096, 4'096, 0, nullptr);
    Require(pipe != INVALID_HANDLE_VALUE, "a pipe to be asked on");
    SECURITY_IMPERSONATION_LEVEL level = SecurityDelegation;
    bool learned = false;
    std::thread curious([&] {
        std::array<std::byte, 64> request{};
        DWORD size = 0;
        (void)ConnectNamedPipe(pipe, nullptr);
        (void)ReadFile(pipe, request.data(), static_cast<DWORD>(request.size()), &size, nullptr);
        HANDLE token = nullptr;
        if (ImpersonateNamedPipeClient(pipe) &&
            OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
            learned = GetTokenInformation(token, TokenImpersonationLevel, &level, sizeof(level),
                                          &size) != FALSE;
            CloseHandle(token);
        }
        RevertToSelf();
        CloseHandle(pipe);
    });
    (void)mcp::AskGtg(Ask(Operation::Status), {name, false});
    curious.join();
    Require(learned && level == SecurityIdentification,
            std::format("identified, no more: {}", static_cast<int>(level)));
}

// --- The answers -----------------------------------------------------------------------------

reader::Value ReadJson(const std::string& text) {
    reader::Limits limits;
    limits.max_bytes = kMaxReplyBytes;
    limits.max_depth = 16;
    auto parsed = reader::Parse(text, limits);
    Require(parsed.value.has_value(), "it is JSON: " + parsed.error + " in " + text.substr(0, 200));
    return std::move(*parsed.value);
}

const reader::Value& At(const reader::Value& value, const std::string_view key) {
    const reader::Value* found = value.Find(key);
    Require(found != nullptr, "it has " + std::string(key));
    return *found;
}

// 2026-12-26 10:53:56.755 UTC.
constexpr answers::Utc kSomeTime{std::chrono::sys_days{std::chrono::year{2026} / 12 / 26} +
                                 std::chrono::milliseconds(39'236'755)};

gtg::hostlog::Frame HostsNow(const gtg::hostlog::Status status) {
    gtg::hostlog::Frame frame;
    frame.captured_at = kSomeTime + std::chrono::milliseconds(120);
    frame.now_ms = 2'000;
    frame.enabled = status != gtg::hostlog::Status::Disabled;
    frame.status = status;
    frame.table_complete = status == gtg::hostlog::Status::Running;
    return frame;
}

bool IsNull(const reader::Value& root, const std::string_view key) {
    return At(root, key).kind == reader::Value::Kind::Null;
}

// Quotes, a control character, a right-to-left override and a line break, as
// a program may name itself.
const std::wstring kNasty =
    std::wstring(L"a\"b\\c\n") + static_cast<wchar_t>(0x202E) + L"d\x01" + std::wstring(300, L'z');

void TestNamesAreCleaned() {
    gtg::topapp::Details details;
    details.measured = 0x1F;
    details.available = 0x1F;
    gtg::topapp::DetailsRow row;
    row.name = kNasty;
    row.processes = 2;
    for (std::size_t c = 0; c < gtg::topapp::kColumnCount; ++c) {
        row.values[c] = 1024.0 * 1024.0 * 5.0;
        row.representatives[c].pid = 77;
    }
    details.rows.assign(gtg::topapp::kDetailsRows, row);
    std::vector<answers::Job> jobs(100, {kNasty, 3, {}});
    const std::string apps = answers::TopAppsJson(details, jobs);
    Require(apps.size() < kMaxReplyBytes, "the largest answer fits");
    const auto root = ReadJson(apps);
    const auto& vram = At(At(root, "records"), "vram");
    const std::string& name = At(At(vram, "apps").items.at(0), "name").text;
    Require(name.starts_with("a\"b\\cd") && name.size() <= answers::kNameBytes,
            "a name is cleaned and cut: " + name);
    Require(At(root, "supervised_jobs").items.size() == answers::kMaxJobs, "jobs are cut too");

    gtg::hostlog::Frame frame = HostsNow(gtg::hostlog::Status::Running);
    frame.hosts.resize(gtg::peer::kMaxPairs);
    for (gtg::hostlog::Host& host : frame.hosts) {
        host.name = kNasty;
        host.heard.state_ms = 1'000;
        host.state.emplace();
        host.state->name = kNasty;
        for (auto& record : host.state->records)
            record.value = 1.0e9F;
    }
    const std::string paired = answers::HostsJson(frame, kSomeTime);
    Require(paired.size() < kMaxReplyBytes, "sixteen hosts fit");
    const auto heard = ReadJson(paired);
    Require(At(At(heard, "hosts").items.at(15), "heard_ms_ago").integer == 1'000, "how long ago");
    Require(At(At(heard, "hosts").items.at(0), "name").text == name, "a host's name as well");
}

void TestStatusWords() {
    answers::StatusView view;
    view.version = "1.2.3";
    view.now = Calm();
    view.allowed = {true, false, false, false, 0, 0};
    auto status = ReadJson(answers::StatusJson(view));
    Require(At(status, "state").text == "armed" && At(status, "protected").boolean, "armed");
    Require(At(status, "trial").kind == reader::Value::Kind::Null, "no trial");
    Require(status.Find("note") == nullptr, "nothing to add");
    const auto& may = At(status, "you_may");
    Require(At(may, "read").boolean && !At(may, "tune_power").boolean &&
                may.Find("minimum_w") == nullptr,
            "what is allowed, and no range where none counts");

    view.trial = gtg::protection::TrialSnapshot{300, 350, 1'500, 1};
    view.now.held = true;
    view.now.held_for_driver_reset = true;
    view.now.state = ProtectionState::ReadyToRestore;
    status = ReadJson(answers::StatusJson(view));
    Require(At(At(status, "trial"), "ends_in_s").integer == 2, "seconds, rounded up");
    const auto& held = At(status, "held");
    Require(At(held, "why").text == "driver_reset" &&
                At(held, "only_the_person_can_release_it").boolean &&
                !At(held, "ready_to_restore").boolean,
            "a driver reset is never ready for an agent");
}

// With a clock of the test's own: a reading has one time, however often it is
// asked for and whatever the clock does.
void TestOneTimeForOneReading() {
    using std::chrono::milliseconds;
    answers::UtcOfReading times;
    Require(!times.At(std::nullopt, kSomeTime), "no reading, no time");

    const auto first = times.At(answers::Taken{5'000, 40}, kSomeTime);
    Require(first == kSomeTime - milliseconds(40), "when it was taken, not when it was asked for");
    Require(times.At(answers::Taken{5'000, 190}, kSomeTime + milliseconds(153)) == first,
            "the same one a little later, by clocks that do not agree to the millisecond");
    Require(times.At(answers::Taken{5'000, 900}, kSomeTime - std::chrono::hours(1)) == first,
            "nor does setting the clock back move it");
    Require(times.At(answers::Taken{5'200, 0}, kSomeTime + milliseconds(160)) ==
                kSomeTime + milliseconds(160),
            "the next one has its own");
    Require(!times.At(std::nullopt, kSomeTime), "and when there is none, none is kept");

    answers::StatusView view;
    view.now = Calm();
    view.card.taken = answers::Taken{5'000, 40};
    view.captured_at = kSomeTime;
    Require(
        At(ReadJson(answers::StatusJson(view)), "captured_at").text == "2026-12-26T10:53:56.755Z",
        "UTC with three decimals");
    view.captured_at = kSomeTime - milliseconds(755);
    Require(
        At(ReadJson(answers::StatusJson(view)), "captured_at").text == "2026-12-26T10:53:56.000Z",
        "also when they are zeros");
}

// One time covers the readings of the card, so all of them are of one look.
void TestReadingsOfOneLook() {
    answers::StatusView view;
    view.now = Calm();
    view.now.temperature_c = 71;
    view.card.taken = answers::Taken{5'000, 0};
    view.card.temperature_c = 64;
    view.captured_at = kSomeTime;
    auto status = ReadJson(answers::StatusJson(view));
    Require(At(status, "temperature_c").integer == 64, "the temperature of that look");

    view.card.temperature_c.reset();
    status = ReadJson(answers::StatusJson(view));
    Require(IsNull(status, "temperature_c"), "which another one does not fill in");

    view.card = {};
    view.captured_at.reset();
    status = ReadJson(answers::StatusJson(view));
    Require(At(status, "temperature_c").integer == 71 && IsNull(status, "captured_at"),
            "with no look at the card, the guard's reading and no time");
}

void TestFpsOfNow() {
    using gtg::fps::Measure;
    using gtg::fps::Snapshot;
    using gtg::fps::Status;
    Snapshot snapshot;
    snapshot.status = Status::Ready;
    snapshot.displayed_fps = 118.44;
    snapshot.identity = {42, 1};
    snapshot.sampled_at_us = 9'000'000;
    const auto now = [&](const std::uint64_t at_us = 9'300'999) {
        return answers::FpsNow(snapshot, at_us);
    };
    Require(now() && now()->rate == 118.44 && !now()->presented, "a rate the dashboard shows");
    Require(now()->taken.id == 9'000'000 && now()->taken.age_ms == 300, "with a time of its own");
    Require(now(8'999'000)->taken.age_ms == 0, "never one ahead of the clock");
    Require(now(11'000'000).has_value() && !now(11'001'000), "not from an observer that stopped");

    snapshot.measure = Measure::Presented;
    Require(now()->presented, "says what was counted");
    snapshot.displayed_fps = 0.0;
    Require(now() && now()->rate == 0.0, "a measured zero is a reading");
    for (const double wrong : {-1.0, std::numeric_limits<double>::infinity(),
                               std::numeric_limits<double>::quiet_NaN()}) {
        snapshot.displayed_fps = wrong;
        Require(!now(), "and this is not");
    }
    snapshot.displayed_fps = 60.0;
    for (const Status status : {Status::Unavailable, Status::Warmup}) {
        snapshot.status = status;
        Require(!now(), "nothing while there is no rate yet");
    }
    Require(!answers::FpsNow({}, 9'300'000), "nor without a program");
}

void TestFpsWords() {
    answers::StatusView view;
    view.now = Calm();
    view.card.taken = answers::Taken{5'000, 0};
    view.captured_at = kSomeTime;
    // A time left over from a program that has gone.
    view.fps_captured_at = kSomeTime;
    auto status = ReadJson(answers::StatusJson(view));
    Require(IsNull(status, "displayed_fps") && IsNull(status, "fps_kind") &&
                IsNull(status, "fps_captured_at"),
            "no rate: null, not zero, and no time");

    view.card.fps = answers::FpsReading{0.0, false, {7, 0}};
    view.fps_captured_at = kSomeTime - std::chrono::milliseconds(255);
    std::string text = answers::StatusJson(view);
    Require(text.find("\"displayed_fps\":0.0,\"fps_kind\":\"displayed\"") != std::string::npos,
            "a real zero is written: " + text);
    status = ReadJson(text);
    Require(At(status, "fps_captured_at").text == "2026-12-26T10:53:56.500Z" &&
                At(status, "captured_at").text == "2026-12-26T10:53:56.755Z",
            "each has its own time");

    view.card.fps->rate = 118.44;
    view.card.fps->presented = true;
    text = answers::StatusJson(view);
    Require(text.find("\"displayed_fps\":118.4,\"fps_kind\":\"presented\"") != std::string::npos,
            "a rate, and what was counted: " + text);

    // The card gone, a program still in front.
    view.card.taken.reset();
    view.captured_at.reset();
    status = ReadJson(answers::StatusJson(view));
    Require(IsNull(status, "captured_at") && !IsNull(status, "fps_captured_at"),
            "neither lends the other its time");
}

void TestHostsListIsWhole() {
    using gtg::hostlog::Status;

    struct Case {
        Status status;
        bool with_hosts;
        const char* word;
        bool on;
        bool whole;
    };

    std::vector<std::string> told;
    for (const Case& c : {Case{Status::Disabled, false, "disabled", false, false},
                          Case{Status::Starting, false, "starting", true, false},
                          Case{Status::Unavailable, false, "unavailable", true, false},
                          Case{Status::Running, false, "running", true, true},
                          Case{Status::Running, true, "running", true, true}}) {
        gtg::hostlog::Frame frame = HostsNow(c.status);
        if (c.with_hosts) frame.hosts.resize(2);
        const auto root = ReadJson(answers::HostsJson(frame, kSomeTime));
        const std::string word = c.word;
        Require(At(root, "status").text == word && At(root, "hosts_is_on").boolean == c.on &&
                    At(root, "table_complete").boolean == c.whole,
                word + " is told");
        Require(At(root, "hosts").items.size() == (c.with_hosts ? 2u : 0u), word + ": its hosts");
        Require(c.whole ? At(root, "captured_at").text == "2026-12-26T10:53:56.755Z"
                        : IsNull(root, "captured_at"),
                word + ": the time of a list there is");
        Require(At(root, "evaluated_at").text == "2026-12-26T10:53:56.875Z",
                word + ": what the ages are reckoned at");
        told.push_back(std::format("{} {} {}", word, c.whole, At(root, "hosts").items.empty()));
    }
    std::ranges::sort(told);
    Require(std::ranges::adjacent_find(told) == told.end(), "five states, told apart");

    // Hosts left in a frame that is not whole would read as the others having
    // been unpaired.
    gtg::hostlog::Frame partial = HostsNow(Status::Unavailable);
    partial.hosts.resize(3);
    Require(At(ReadJson(answers::HostsJson(partial, kSomeTime)), "hosts").items.empty(),
            "part of a list is not given");
}

// The ID is the pairing's, whatever happens to the name, the order and the
// link, and it is the one the Hosts log writes.
void TestHostsKeepTheirIds() {
    using gtg::hostlog::Host;
    gtg::hostlog::Frame frame = HostsNow(gtg::hostlog::Status::Running);
    const auto host = [](const std::uint64_t id, const wchar_t* name, const float temperature) {
        Host made;
        made.id = id;
        made.name = name;
        made.heard.state_ms = 1'500;
        made.state.emplace();
        made.state->records[0].value = temperature;
        return made;
    };
    frame.hosts = {host(0x2A, L"twin", 40.0F), host(0xFEDC'BA98'7654'3210, L"twin", 60.0F)};

    const auto temperatures = [&] {
        const auto answer = ReadJson(answers::HostsJson(frame, kSomeTime));
        const auto line = ReadJson(gtg::hostlog::FormatLine(frame, "run"));
        const auto& given = At(answer, "hosts").items;
        const auto& logged = At(line, "hosts").items;
        Require(given.size() == logged.size(), "as many as in the log");
        std::vector<std::pair<std::string, std::string>> named;
        for (std::size_t i = 0; i < given.size(); ++i) {
            Require(At(given[i], "id").text == At(logged[i], "id").text, "the log's ID");
            named.emplace_back(At(given[i], "id").text, At(given[i], "name").text);
        }
        return named;
    };
    using Named = std::vector<std::pair<std::string, std::string>>;
    Require(temperatures() == Named{{"000000000000002a", "twin"}, {"fedcba9876543210", "twin"}},
            "two of one name, told apart, leading zeros and all");

    std::swap(frame.hosts[0], frame.hosts[1]);
    frame.hosts[1].name = L"renamed";
    Require(temperatures() == Named{{"fedcba9876543210", "twin"}, {"000000000000002a", "renamed"}},
            "moved and renamed, each keeps its own");

    frame.hosts[0].heard.goodbye_ms = 1'900;
    frame.hosts[1] = Host{0x2A, L"", {}, std::nullopt};
    const auto root = ReadJson(answers::HostsJson(frame, kSomeTime));
    const auto& gone = At(root, "hosts").items.at(0);
    const auto& silent = At(root, "hosts").items.at(1);
    Require(At(gone, "presence").text == "offline" && At(gone, "id").text == "fedcba9876543210",
            "one that said goodbye is still paired");
    Require(At(silent, "presence").text == "not_heard" && IsNull(silent, "heard_ms_ago") &&
                At(silent, "id").text == "000000000000002a" &&
                At(silent, "name").text == "Host-000000000000002a",
            "and so is one never heard, which has no name but the ID");
}

void TestHostsReadings() {
    gtg::hostlog::Frame frame = HostsNow(gtg::hostlog::Status::Running);
    frame.hosts.resize(3);
    for (int i = 0; i < 2; ++i) {
        frame.hosts[i].id = static_cast<std::uint64_t>(i) + 1;
        frame.hosts[i].heard.state_ms = 1'500;
        frame.hosts[i].state.emplace();
        frame.hosts[i].state->version = {1, 3, 16};
        for (auto& record : frame.hosts[i].state->records)
            record.value = 50.0F;
        frame.hosts[i].state->records[7].value2 = 7.0F;
    }
    frame.hosts[1].state->stale = true;
    frame.hosts[1].state->records[6].alarm = true;
    frame.hosts[1].state->records[2].raised = true;
    const auto root = ReadJson(answers::HostsJson(frame, kSomeTime));
    const auto& hosts = At(root, "hosts").items;
    Require(!At(hosts[0], "stale").boolean && At(hosts[1], "stale").boolean,
            "a host's own word on its readings");
    Require(At(hosts[2], "stale").boolean, "nothing heard is as old as it gets");
    const auto& records = At(hosts[1], "records");
    Require(At(At(records, "fps"), "alarm").boolean && !At(At(records, "fps"), "raised").boolean &&
                !At(At(records, "vram"), "alarm").boolean &&
                At(At(records, "vram"), "raised").boolean,
            "raised and alarm, each as it was sent");

    // What the first release with this answer had is still there, as it was.
    using Kind = reader::Value::Kind;
    Require(At(root, "hosts_is_on").kind == Kind::Bool && At(root, "hosts").IsArray(), "the list");
    Require(At(hosts[0], "name").IsString() && At(hosts[0], "presence").text == "online" &&
                At(hosts[0], "heard_ms_ago").integer == 500 &&
                At(hosts[0], "version").text == "1.3.16" &&
                At(hosts[0], "protection").text == "unknown",
            "a host");
    const auto& own = At(hosts[0], "records");
    Require(At(At(own, "temperature"), "value").kind == Kind::Number &&
                At(At(own, "temperature"), "unit").text == "C" &&
                At(At(own, "network"), "received").kind == Kind::Number &&
                At(At(own, "network"), "sent").kind == Kind::Number &&
                At(At(own, "network"), "unit").text == "bytes_per_second" &&
                At(At(own, "network"), "raised").kind == Kind::Bool,
            "and its readings");
}

// `protected` is never claimed for a state that is not verified to be so.
void TestNeverClaimsProtection() {
    const auto claims = [](const Situation& now) {
        answers::StatusView view;
        view.now = now;
        return At(ReadJson(answers::StatusJson(view)), "protected").boolean;
    };
    Situation now = Calm();
    Require(claims(now), "armed");
    now.state = ProtectionState::PreTrip;
    Require(claims(now), "near the trigger");
    now.state = ProtectionState::SafeLatched;
    now.held = true;
    Require(claims(now), "held at a verified safe power");
    now.held = false;
    Require(!claims(now), "latched, but not verified");
    for (const ProtectionState state :
         {ProtectionState::MonitorOnly, ProtectionState::Fault, ProtectionState::GpuUnavailable}) {
        now = Calm();
        now.state = state;
        Require(!claims(now), "a state without protection");
        now.held = true;
        Require(!claims(now), "whatever else is said");
    }
    now = Calm();
    now.worker_ready = false;
    Require(!claims(now), "no worker");
    now = Calm();
    now.card.present = false;
    Require(!claims(now), "no card");
}

void TestJournal() {
    Journal journal;
    for (int i = 0; i < 40; ++i) {
        gtg::agent::Event event;
        event.kind = gtg::agent::Event::Kind::Trip;
        event.why = Word(TripReason::HardLimit);
        event.temperature_c = i;
        journal.Add(std::move(event));
    }
    gtg::agent::Event change;
    change.kind = gtg::agent::Event::Kind::SettingsChanged;
    change.by = gtg::agent::Event::By::Agent;
    change.before = Saved();
    change.after = Saved();
    change.after.normal_power_w = 300;
    journal.Add(std::move(change));
    const auto root = ReadJson(EventsJson(journal));
    const auto& events = At(root, "events").items;
    Require(events.size() == kJournalSize, "the last 32");
    Require(At(events.front(), "kind").text == "settings_changed" &&
                At(At(events.front(), "after"), "working_limit_w").integer == 300,
            "newest first");
    Require(At(events.back(), "temperature_c").integer == 9, "the oldest are gone");
}

// --- A stand-in Tray with the real worker --------------------------------------------------

class Desk final : public AgentDesk {
public:
    LocalProtectionWorker worker;
    ProtectionConfig config{Saved()};
    bool settled{true};
    bool person_busy{false};
    bool service{false};
    std::optional<std::string> top_apps;
    std::optional<answers::Taken> card_taken;
    std::optional<answers::FpsReading> fps;
    UpdateStep update{UpdateStep::None};
    int applied{0};

    Situation AgentSituation() override {
        const auto now = worker.Snapshot();
        Situation situation = Calm();
        situation.service_owns = service;
        situation.worker_ready = now.running && now.nvml_ready;
        situation.state = now.state;
        situation.held = now.safe_latched;
        situation.held_for_driver_reset = now.driver_reset_latched;
        situation.temperature_c = now.temperature_c;
        situation.saved = config;
        situation.settled = settled;
        situation.trial_running = now.trial.has_value();
        situation.change_running = person_busy;
        situation.update = update;
        return situation;
    }

    answers::Readings AgentReadings() override {
        answers::Readings readings;
        readings.gpu_name = "Stand-in";
        readings.power_limit_w = TheWorld().LimitWatts();
        readings.taken = card_taken;
        readings.fps = fps;
        return readings;
    }

    std::string AgentVersion() override { return "0.0.0"; }

    std::optional<std::string> AgentTopApps() override { return top_apps; }

    std::string AgentHosts(const std::uint64_t) override {
        return answers::HostsJson(HostsNow(gtg::hostlog::Status::Disabled), std::nullopt);
    }

    LocalProtectionWorker& AgentWorker() override { return worker; }

    void AgentApplied(const LocalProtectionWorker::ApplyCompletion& done) override {
        config = done.config;
        settled = true;
        ++applied;
    }
};

struct Tray {
    std::wstring name;
    Desk desk;
    AgentAccess access;

    explicit Tray(const Permissions& allowed = Everything(),
                  const ProtectionConfig& config = Saved())
        : Tray(TestPipe(L"tray"), allowed, config) {}

    ~Tray() {
        access.Stop();
        desk.worker.Stop();
    }

    // Asks as a client does while the window keeps ticking.
    mcp::PipeReply Send(const Request& request) {
        std::atomic<bool> done{false};
        mcp::PipeReply reply;
        std::thread client([&] {
            reply = mcp::AskGtg(request, {name, false});
            done.store(true);
        });
        while (!done.load()) {
            access.Tick(GetTickCount64());
            Sleep(10);
        }
        client.join();
        return reply;
    }

    reader::Value Ok(const Request& request) {
        const auto reply = Send(request);
        Require(reply.status == mcp::PipeReply::Status::Answered && reply.result == Result::Ok,
                "done: " + reply.json);
        return ReadJson(reply.json);
    }

    std::string Refused(const Request& request) {
        const auto reply = Send(request);
        Require(reply.result == Result::Refused, "refused: " + reply.json);
        return At(ReadJson(reply.json), "error").text;
    }

    // Changes are two seconds apart.
    void LetTimePass() { TickFor(static_cast<int>(kBetweenChangesMs) + 50); }

    void TickFor(const int milliseconds) {
        const ULONGLONG until = GetTickCount64() + static_cast<ULONGLONG>(milliseconds);
        while (GetTickCount64() < until) {
            access.Tick(GetTickCount64());
            Sleep(10);
        }
    }

    bool TickUntil(const std::function<bool()>& condition, const int milliseconds = 4'000) {
        return WaitFor(
            [&] {
                access.Tick(GetTickCount64());
                return condition();
            },
            milliseconds);
    }

    std::vector<std::pair<std::string, std::string>> Events() {
        std::vector<std::pair<std::string, std::string>> list;
        const auto root = Ok(Ask(Operation::Events));
        for (const auto& event : At(root, "events").items) {
            const auto* why = event.Find("why");
            list.emplace_back(At(event, "kind").text + " by " + At(event, "by").text,
                              why != nullptr ? why->text : "");
        }
        return list;
    }

private:
    Tray(Server::Options options, const Permissions& allowed, const ProtectionConfig& config)
        : name(options.pipe), access(desk, std::move(options)) {
        TheWorld().Reset();
        desk.config = config;
        Require(desk.worker.Start(config, {}), "the worker starts");
        Require(WaitFor([&] {
                    const auto now = desk.worker.Snapshot();
                    return now.temperature_c && now.state == ProtectionState::Armed;
                }),
                "the worker is armed");
        access.Allow(allowed);
        access.Tick(GetTickCount64());
    }
};

void TestNothingAllowedNoPipe() {
    Tray tray{Permissions{}};
    Require(!tray.access.Listening(), "nothing allowed, nothing listening");
    Require(tray.Send(Ask(Operation::Status)).status == mcp::PipeReply::Status::NotRunning,
            "there is no pipe at all");
    tray.access.Allow({true, false, false, false, 0, 0});
    Require(tray.TickUntil([&] { return tray.access.Listening(); }), "allowed, it listens");
    Require(At(tray.Ok(Ask(Operation::Status)), "state").text == "armed", "and answers");
    Require(tray.Refused(TryFor(300)) == "not_permitted", "what is allowed");
    tray.access.Allow({});
    Require(!tray.access.Listening(), "and taken back, it stops at once");
}

// The time of a reading through the pipe, by the real clock.
void TestTimesThroughThePipe() {
    Tray tray;
    const auto now = [] {
        return std::format("{:%FT%T}Z", std::chrono::floor<std::chrono::milliseconds>(
                                            std::chrono::system_clock::now()));
    };
    const auto times = [&] {
        const auto status = tray.Ok(Ask(Operation::Status));
        const auto text = [&](const std::string_view key) {
            return IsNull(status, key) ? std::string("null") : At(status, key).text;
        };
        return std::pair{text("captured_at"), text("fps_captured_at")};
    };
    Require(times() == std::pair<std::string, std::string>{"null", "null"}, "nothing was read");

    const std::string before = now();
    tray.desk.card_taken = answers::Taken{1'000, 0};
    tray.desk.fps = answers::FpsReading{60.0, false, {77, 0}};
    const auto first = times();
    const std::string after = now();
    Require(before <= first.first && first.first <= after && before <= first.second &&
                first.second <= after,
            "UTC, now: " + first.first + " and " + first.second);

    tray.TickFor(60);
    Require(times() == first, "asked again about the same readings: the same times");
    tray.desk.card_taken = answers::Taken{1'200, 0};
    const auto second = times();
    Require(second.first > first.first && second.second == first.second,
            "the card was read again, the rate was not");
    tray.desk.card_taken.reset();
    tray.desk.fps = answers::FpsReading{61.0, false, {78, 0}};
    const auto third = times();
    Require(third.first == "null" && third.second > second.second, "and the other way around");
}

void TestTryAndRevert() {
    Tray tray;
    const auto tried = tray.Ok(TryFor(300));
    Require(TheWorld().LimitWatts() == 300 && !At(tried, "saved").boolean, "300 W is tried");
    Require(!TheWorld().Stored() && tray.desk.applied == 0,
            "nothing is saved, the window unchanged");
    Require(tray.TickUntil([&] { return tray.desk.worker.Snapshot().trial.has_value(); }), "seen");
    const auto status = tray.Ok(Ask(Operation::Status));
    Require(At(At(status, "trial"), "working_limit_w").integer == 300 &&
                At(At(status, "settings"), "working_limit_w").integer == 350,
            "status tells the trial from the settings");
    Require(tray.Refused(TryFor(320)) == "too_soon", "not another one at once");
    const auto back = tray.Ok(Ask(Operation::Revert));
    Require(At(back, "result").text == "trial_ended" && TheWorld().LimitWatts() == 350,
            "a revert ends it at once");
    Require(tray.Refused(Ask(Operation::Revert)) == "nothing_to_revert", "once");
    const auto events = tray.Events();
    Require(events.size() == 2 && events[0].first == "trial_ended by gtg" &&
                events[0].second == "reverted" && events[1].first == "trial_started by agent",
            "both are recorded");
}

void TestApplyAndPutBack() {
    Tray tray;
    const auto applied = tray.Ok(ApplyLimit(300));
    Require(At(applied, "saved").boolean && TheWorld().Stored()->normal_power_w == 300, "saved");
    Require(tray.desk.config.normal_power_w == 300, "the window shows it");
    tray.LetTimePass();
    (void)tray.Ok(ApplyLimit(320));
    tray.LetTimePass();
    const auto back = tray.Ok(Ask(Operation::Revert));
    Require(At(back, "result").text == "put_back" && tray.desk.config.normal_power_w == 350,
            "what was there before the first change comes back");
    Require(TheWorld().Stored()->normal_power_w == 350, "saved as well");
    tray.LetTimePass();
    Require(tray.Refused(Ask(Operation::Revert)) == "nothing_to_revert", "once");

    // The person's own change is not something to undo.
    (void)tray.Ok(ApplyLimit(300));
    ProtectionConfig own = tray.desk.config;
    own.normal_power_w = 310;
    tray.access.PersonApplied(tray.desk.config, own);
    tray.desk.config = own;
    Require(tray.Refused(Ask(Operation::Revert)) == "nothing_to_revert", "the person decided");
    const auto events = tray.Events();
    Require(events.front().first == "settings_changed by person", "and that is recorded");
}

// What GTG proposed for a card nobody had set up is not a setting to go back to.
void TestAProposalIsNotPutBack() {
    Tray tray;
    tray.desk.settled = false;
    (void)tray.Ok(ApplyLimit(300));
    tray.LetTimePass();
    Require(tray.Refused(Ask(Operation::Revert)) == "nothing_to_revert",
            "a proposal was nobody's choice");
}

void TestRevokedDuringATrial() {
    Tray tray;
    (void)tray.Ok(TryFor(450));
    Require(tray.TickUntil([&] { return tray.desk.worker.Snapshot().trial.has_value(); }),
            "trying");
    Permissions read_only{};
    read_only.read = true;
    tray.access.Allow(read_only);
    Require(tray.TickUntil([] { return TheWorld().LimitWatts() == 350; }, 1'000),
            "taking the permission back ends the trial");
    Require(tray.TickUntil([&] { return !tray.desk.worker.Snapshot().trial; }), "gone");
    tray.TickFor(50);
    const auto events = tray.Events();
    Require(events.front().second == "permission_withdrawn", "and says why");
}

void TestHeldAndRestored() {
    Tray tray;
    (void)tray.Ok(TryFor(450));
    TheWorld().SetTemperature(90);
    Require(tray.TickUntil([&] { return tray.desk.worker.Snapshot().safe_latched; }), "it trips");
    auto status = tray.Ok(Ask(Operation::Status));
    Require(At(At(status, "held"), "why").text == "trigger_temperature" &&
                At(status, "protected").boolean,
            "status says held, and why");
    Require(tray.Refused(ApplyLimit(300)) == "held", "no change while held");
    Require(tray.Refused(Ask(Operation::Restore)) == "not_cool_yet", "and no way around cooling");

    TheWorld().SetTemperature(50);
    Require(tray.TickUntil([&] {
        return tray.desk.worker.Snapshot().state == ProtectionState::ReadyToRestore;
    }),
            "it cools");
    tray.LetTimePass();
    const auto restored = tray.Ok(Ask(Operation::Restore));
    Require(At(restored, "working_limit_w").integer == 350 && TheWorld().LimitWatts() == 350,
            "restored to the saved limit, not to the one being tried");
    Require(
        tray.TickUntil([&] { return tray.desk.worker.Snapshot().state == ProtectionState::Armed; }),
        "armed");
    tray.TickFor(50);
    const auto events = tray.Events();
    std::string all;
    for (const auto& [what, why] : events)
        all += what + " (" + why + "); ";
    Require(events.size() == 4 && events[0].first == "restore by agent" &&
                events[1].second == "trip" && events[2].first == "trip by gtg",
            "trial, trip, its end and the restore, not " + all);
}

void TestRefusedWrite() {
    Tray tray;
    TheWorld().Refuse({300});
    Require(tray.Refused(ApplyLimit(300)) == "write_failed", "a limit the card does not take");
    Require(TheWorld().LimitWatts() == 250 && tray.desk.config.normal_power_w == 350,
            "leaves it at safe power and the settings as they were");
}

void TestPersonAndAgent() {
    Tray tray;
    tray.desk.person_busy = true;
    Require(tray.Refused(TryFor(300)) == "busy", "the person's change is under way");
    tray.desk.person_busy = false;
    tray.desk.service = true;
    Require(tray.Refused(TryFor(300)) == "service_mode", "the Service owns the card");
    Require(At(tray.Ok(Ask(Operation::Status)), "note").text.find("service") != std::string::npos,
            "and says so");
}

void TestTopAppsWait() {
    Tray tray;
    Require(!tray.access.WantsTopApps(GetTickCount64()), "nobody asked");
    std::atomic<bool> done{false};
    mcp::PipeReply reply;
    std::thread client([&] {
        reply = mcp::AskGtg(Ask(Operation::TopApps), {tray.name, false});
        done.store(true);
    });
    Require(tray.TickUntil([&] { return tray.access.WantsTopApps(GetTickCount64()); }), "wanted");
    tray.TickFor(300);
    const bool waited = !done.load();
    tray.desk.top_apps = "{\"records\":{}}";
    const bool answered = tray.TickUntil([&] { return done.load(); });
    client.join();
    Require(waited && answered && reply.json == "{\"records\":{},\"gtg_version\":\"0.0.0\"}",
            "answered once there is a table");
    Require(tray.access.WantsTopApps(GetTickCount64()), "kept a while for the next question");
    Require(!tray.access.WantsTopApps(GetTickCount64() + 11'000), "and then let go");
}

// What the tool of the first release with this interface accepts, written out so
// that it stays what it was. A client can still run that one in front of a GTG
// of any later release.
struct OldToolReads {
    std::uint32_t magic, length, reserved;
    std::uint16_t version, result;
    std::string json;
};

OldToolReads AskAsAnOldTool(Tray& tray, const Request& request) {
    std::atomic<bool> done{false};
    std::vector<char> message(16 + 65'536);
    DWORD size = 0;
    std::thread client([&] {
        constexpr DWORD kAccess = (FILE_GENERIC_READ | FILE_GENERIC_WRITE) &
                                  ~static_cast<DWORD>(FILE_CREATE_PIPE_INSTANCE);
        const HANDLE pipe =
            CreateFileW(tray.name.c_str(), kAccess, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        DWORD mode = PIPE_READMODE_MESSAGE;
        (void)SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
        DWORD sent = 0;
        if (!WriteFile(pipe, &request, sizeof(request), &sent, nullptr) ||
            !ReadFile(pipe, message.data(), static_cast<DWORD>(message.size()), &size, nullptr)) {
            size = 0;
        }
        CloseHandle(pipe);
        done.store(true);
    });
    (void)tray.TickUntil([&] { return done.load(); }, 10'000);
    client.join();
    Require(size >= 16, "an answer with a header");

    OldToolReads reads{};
    std::memcpy(&reads.magic, message.data(), 4);
    std::memcpy(&reads.version, message.data() + 4, 2);
    std::memcpy(&reads.result, message.data() + 6, 2);
    std::memcpy(&reads.length, message.data() + 8, 4);
    std::memcpy(&reads.reserved, message.data() + 12, 4);
    reads.json.assign(message.data() + 16, size - 16);
    return reads;
}

void TestAnOldToolReadsEveryAnswer() {
    Tray tray;
    tray.desk.top_apps = "{\"records\":{}}";
    constexpr std::uint16_t kOk = 0;
    constexpr std::uint16_t kRefused = 1;
    const auto reads = [&](const Request& request, const std::uint16_t result,
                           const std::string& what) {
        const OldToolReads old = AskAsAnOldTool(tray, request);
        Require(old.magic == 0x5241'5447 && old.version == 1 && old.reserved == 0 &&
                    old.length == old.json.size() && old.length <= 65'536,
                what + ": a header it accepts");
        Require(old.result == result, std::format("{}: result {}", what, old.result));
        const auto root = ReadJson(old.json);
        Require(At(root, "gtg_version").text == "0.0.0", what + ": the version is in the JSON");
        return root;
    };
    const auto status = reads(Ask(Operation::Status), kOk, "status");
    Require(At(status, "version").text == "0.0.0", "and where that tool's status has it");
    (void)reads(Ask(Operation::TopApps), kOk, "apps");
    (void)reads(Ask(Operation::Hosts), kOk, "hosts");
    (void)reads(Ask(Operation::Events), kOk, "events");
    (void)reads(Ask(Operation::Restore), kRefused, "a refusal");
    (void)reads(TryFor(300), kOk, "a trial");
    (void)reads(Ask(Operation::Revert), kOk, "its end");
    tray.LetTimePass();
    (void)reads(ApplyLimit(300), kOk, "an Apply");

    const OldToolReads unknown = AskAsAnOldTool(tray, Ask(static_cast<Operation>(40)));
    Require(unknown.magic == 0x5241'5447 && unknown.version == 1 && unknown.reserved == 0 &&
                unknown.result == 6 && unknown.json.empty(),
            "an unknown operation: a result without a body, which that tool calls failed");
}

// An update waits for a trial, goes in the gap after it, and nothing begins
// once it has begun.
void TestTrialsAroundAnUpdate() {
    Tray tray;
    Require(tray.access.Quiet(GetTickCount64()), "nothing was asked for yet");
    (void)tray.Ok(TryFor(300));
    Require(!tray.access.Quiet(GetTickCount64()),
            "a trial just begun holds the update, whatever the worker shows");
    tray.desk.update = UpdateStep::Waiting;
    tray.LetTimePass();
    Require(tray.access.Quiet(GetTickCount64()), "after a while the worker shows it");
    Require(tray.Refused(TryFor(320)) == "update_waiting", "its place is not taken");
    Require(TheWorld().LimitWatts() == 300, "and it runs on");

    // An agent that ends one trial and asks for the next in the same breath.
    // The Tray asks its updater before it takes what agents want, so the
    // update has its turn between the two.
    std::atomic<bool> done{false};
    bool under_way = false;
    mcp::PipeReply ended;
    mcp::PipeReply next;
    std::thread client([&] {
        ended = mcp::AskGtg(Ask(Operation::Revert), {tray.name, false});
        next = mcp::AskGtg(TryFor(320), {tray.name, false});
        done.store(true);
    });
    while (!done.load()) {
        const std::uint64_t now = GetTickCount64();
        if (tray.access.Quiet(now) && !tray.desk.worker.Snapshot().trial) {
            tray.desk.update = UpdateStep::HandedOver;
        }
        tray.access.Tick(now);
        under_way = under_way || !tray.access.Quiet(now + 60'000);
        Sleep(10);
    }
    client.join();
    Require(ended.result == Result::Ok, "the trial is ended: " + ended.json);
    Require(under_way, "and until it was, it held the update, however long it took");
    Require(next.result == Result::Refused && At(ReadJson(next.json), "error").text == "updating",
            "the update goes before the next one: " + next.json);
    Require(TheWorld().LimitWatts() == 350, "at the saved limit");
    Require(tray.Refused(ApplyLimit(320)) == "updating", "nor an Apply after that");
    (void)tray.Ok(Ask(Operation::Status));
}

// --- The guide -------------------------------------------------------------------------------

// A folder of the test's own, gone afterwards.
struct Folder {
    std::filesystem::path path;

    explicit Folder(const std::wstring& name)
        : path(std::filesystem::temp_directory_path() /
               std::format(L"gtg-agent-tests-{}-{}", GetCurrentProcessId(), name)) {
        std::filesystem::create_directories(path);
    }

    ~Folder() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
};

std::string FileText(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void Plant(const std::filesystem::path& file, const std::string& text) {
    std::ofstream(file, std::ios::binary) << text;
}

void TestGuideText() {
    for (const std::wstring path :
         {LR"(D:\tools\gtg\gtg-mcp.exe)", LR"(C:\Program Files\It's GTG\gtg-mcp.exe)",
          L"D:\\\u5de5\u5177\\gtg \u65b0\u7248\\gtg-mcp.exe"}) {
        const std::string text = GuideText(Utf8(path), "9.8.7");
        const std::string start = "```json\n";
        const std::size_t from = text.find(start);
        Require(from != std::string::npos, "it has the usual JSON entry");
        const std::size_t body = from + start.size();
        const auto entry = ReadJson(text.substr(body, text.find("```", body) - body));
        const auto& server = At(At(entry, "mcpServers"), "gtg");
        Require(At(server, "command").text == Utf8(path), "which names the program, escaped");
        Require(At(server, "args").items.empty(), "without arguments");
        Require(text.starts_with("# gtg-mcp.exe 9.8.7:"), "and the version");
        Require(text.find("\"" + Utf8(path) + "\" --json gtg_status") != std::string::npos,
                "how to check it");
        Require(text.find('\r') == std::string::npos && text.back() == '\n', "in whole lines");
        for (const char* needed :
             {"not_opened_to_agents", "Agent Access...", "Do not copy it", "reconnect"}) {
            Require(text.find(needed) != std::string::npos, std::string("it says ") + needed);
        }
    }
}

void TestWhereToSetUpFrom() {
    using namespace gtg::mcp;
    Require(std::wstring_view(kUpdateListName) == gtg::update::kManifestFileName,
            "the list has the name the updater gives it");

    for (const wchar_t* shared :
         {LR"(\\server\share\GTG\gtg-mcp.exe)", LR"(\\?\UNC\server\share\gtg-mcp.exe)",
          LR"(\\?\unc\server\share\gtg-mcp.exe)"}) {
        Require(OverTheNetwork(shared), "a share: " + Utf8(shared));
    }
    const Folder folder(L"where");
    const std::wstring local = folder.path.native();
    for (const std::wstring& here : {local, LR"(\\?\)" + local, std::wstring(L"gtg-mcp.exe")})
        Require(!OverTheNetwork(here), "on this computer: " + Utf8(here));

    // The root of a source and the builds under it, and nothing else near it.
    const auto in = [&](const wchar_t* under) {
        return InUpdateSource(folder.path / under / kAgentProgramName);
    };
    for (const wchar_t* under : {L"builds\\0A1B\\overlay", L"mine\\0A1B\\overlay", L"GTG"})
        create_directories(folder.path / under);
    Require(!in(L"") && !in(L"builds\\0A1B\\overlay"), "no list, no source");
    Plant(folder.path / kUpdateListName, "{}");
    Require(in(L"") && in(L"builds\\0A1B\\overlay") && in(L"Builds\\0A1B\\overlay"),
            "a source's own copies");
    Require(!in(L"GTG") && !in(L"mine\\0A1B\\overlay") && !in(L"builds\\0A1B"),
            "a GTG installed in a folder of its own beside them is not one");
}

void TestSetupText() {
    using gtg::mcp::SetupText;
    const Folder home(L"setup");
    const auto gtg = home.path / L"GpuThermalGuard.exe";
    const auto beside = home.path / kAgentProgramName;
    const std::filesystem::path shared = LR"(\\server\share\GTG\gtg-mcp.exe)";
    const std::string there = Utf8(beside.native());

    // On this computer the guide is the one GTG writes, whatever else runs.
    for (const std::filesystem::path& running : {std::filesystem::path{}, gtg}) {
        Require(SetupText(beside, running, "9.8.7") == GuideText(there, "9.8.7"),
                "an installed copy gets the guide alone");
    }

    const std::string early = SetupText(shared, gtg, "9.8.7");
    Require(early.find("have the person update GTG first") != std::string::npos,
            "a GTG that has no tool beside it yet");
    Plant(beside, "x");
    const std::string known = SetupText(shared, gtg, "9.8.7");
    Require(known.starts_with("> **Do not set up this copy of gtg-mcp.exe:** `" +
                              Utf8(shared.native()) + "`\n"),
            "it says which one not to use");
    Require(known.find("GTG runs from `" + Utf8(home.path.native()) + "`") != std::string::npos &&
                known.find("update GTG first") == std::string::npos,
            "and where the other one is");
    Require(known.ends_with("\n\n" + GuideText(there, "9.8.7")), "then the guide for that one");

    const std::string unknown = SetupText(shared, {}, "9.8.7");
    Require(unknown.ends_with("\n\n" + GuideText("<folder of GTG>\\gtg-mcp.exe", "9.8.7")),
            "without a GTG the folder is left to fill in");
    Require(unknown.find("No running GTG was found") != std::string::npos, "and it says why");

    // Its own copy reached by another name, as over a share, is named where it is.
    const Folder other(L"other");
    Plant(other.path / gtg::mcp::kUpdateListName, "{}");
    create_hard_link(beside, other.path / kAgentProgramName);
    Require(SetupText(other.path / kAgentProgramName, gtg, "9.8.7") == GuideText(there, "9.8.7"),
            "the same file by another name");

    // A GTG that runs from the source itself: its copy is the right one.
    Plant(home.path / gtg::mcp::kUpdateListName, "{}");
    Require(SetupText(beside, gtg, "9.8.7") == GuideText(there, "9.8.7"),
            "a GTG that runs there is named as it is");
    Require(SetupText(beside, {}, "9.8.7") != GuideText(there, "9.8.7"), "but only that one");
}

void TestGuideFile() {
    using gtg::tray::GuideFile;
    using gtg::tray::WriteAgentGuide;
    const Folder folder(L"guide");
    const auto guide = folder.path / kGuideFileName;
    const auto fresh = folder.path / (std::wstring(kGuideFileName) + L".new");
    unsigned long error = 0;

    Require(WriteAgentGuide(folder.path, "one", error) == GuideFile::Written, "written");
    Require(FileText(guide) == "one" && !exists(fresh), "and nothing else left");
    const auto when = last_write_time(guide);
    Sleep(30);
    Require(WriteAgentGuide(folder.path, "one", error) == GuideFile::Current &&
                last_write_time(guide) == when,
            "the same text is not written again");
    Require(WriteAgentGuide(folder.path, "two", error) == GuideFile::Written &&
                FileText(guide) == "two",
            "another one is");

    // Somebody else's file under the guide's name, and under the name it is
    // written under: neither is written to.
    const auto victim = folder.path / L"victim.txt";
    for (const auto& planted : {guide, fresh}) {
        Plant(victim, "precious");
        remove(planted);
        create_hard_link(victim, planted);
        Require(WriteAgentGuide(folder.path, "three", error) == GuideFile::Written, "written");
        Require(FileText(victim) == "precious", "not into the file a link leads to");
        Require(FileText(guide) == "three" && !exists(fresh), "but in its place");
        remove(guide);
    }
    for (const auto& planted : {guide, fresh}) {
        Plant(victim, "three");
        if (!CreateSymbolicLinkW(planted.c_str(), victim.c_str(),
                                 SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
            std::cout << "       (no right to make symbolic links here)\n";
            break;
        }
        Require(WriteAgentGuide(folder.path, "three", error) == GuideFile::Written,
                "a symbolic link is not the guide, even with the same text");
        Require(!is_symlink(guide) && FileText(guide) == "three" && !exists(fresh),
                "a file of its own takes its place");
        Plant(guide, "four");
        Require(FileText(victim) == "three", "which has nothing to do with the other");
        remove(guide);
    }

    // It cannot be written: told, and what was there stays.
    create_directory(guide);
    Plant(guide / L"inside.txt", "precious");
    Require(WriteAgentGuide(folder.path, "five", error) == GuideFile::Failed && error != 0,
            "a folder under its name");
    Require(FileText(guide / L"inside.txt") == "precious" && !exists(fresh), "is left alone");
    Require(
        WriteAgentGuide(folder.path / L"nowhere", "five", error) == GuideFile::Failed && error != 0,
        "a folder that is not there");
}

// --- The program an agent starts, speaking to the stand-in -----------------------------------

// gtg-mcp.exe as an MCP client runs it: a child with pipes for stdin and
// stdout. This build of it differs in one thing: its pipe's name is taken from
// the environment.
std::filesystem::path AgentProgramUnderTest() {
    std::wstring self(32'768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
    return std::filesystem::path(self).parent_path() / L"gtg_mcp_under_test.exe";
}

class AgentProcess {
public:
    AgentProcess(const std::wstring& pipe, const std::wstring& arguments = {},
                 const std::filesystem::path& program = AgentProgramUnderTest(),
                 const HANDLE token = nullptr) {
        SetEnvironmentVariableW(L"GTG_MCP_TEST_PIPE", pipe.c_str());
        std::wstring command =
            L"\"" + program.native() + L"\"" + (arguments.empty() ? L"" : L" " + arguments);

        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE child_in = nullptr;
        HANDLE child_out = nullptr;
        Require(CreatePipe(&child_in, &in_, &inherit, 0) &&
                    CreatePipe(&out_, &child_out, &inherit, 0) &&
                    SetHandleInformation(in_, HANDLE_FLAG_INHERIT, 0) &&
                    SetHandleInformation(out_, HANDLE_FLAG_INHERIT, 0),
                "pipes for the child");
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = child_in;
        startup.hStdOutput = child_out;
        startup.hStdError = child_out;
        PROCESS_INFORMATION process{};
        const BOOL started =
            token == nullptr
                ? CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                 nullptr, nullptr, &startup, &process)
                : CreateProcessAsUserW(token, nullptr, command.data(), nullptr, nullptr, TRUE,
                                       CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
        CloseHandle(child_in);
        CloseHandle(child_out);
        Require(started != FALSE, "gtg_mcp_under_test.exe starts");
        CloseHandle(process.hThread);
        process_ = process.hProcess;
        reading_ = std::thread([this] {
            char block[4'096];
            DWORD read = 0;
            while (ReadFile(out_, block, sizeof(block), &read, nullptr) && read != 0) {
                std::scoped_lock lock(mutex_);
                said_.append(block, read);
            }
        });
    }

    ~AgentProcess() {
        CloseIn();
        if (WaitForSingleObject(process_, 5'000) != WAIT_OBJECT_0) TerminateProcess(process_, 99);
        reading_.join();
        CloseHandle(out_);
        CloseHandle(process_);
    }

    AgentProcess(const AgentProcess&) = delete;
    AgentProcess& operator=(const AgentProcess&) = delete;

    void Say(const std::string& line) {
        const std::string whole = line + "\n";
        DWORD wrote = 0;
        Require(WriteFile(in_, whole.data(), static_cast<DWORD>(whole.size()), &wrote, nullptr) &&
                    wrote == whole.size(),
                "the child listens");
    }

    void CloseIn() {
        if (in_ != nullptr) CloseHandle(in_);
        in_ = nullptr;
    }

    [[nodiscard]] std::string Said() {
        std::scoped_lock lock(mutex_);
        return said_;
    }

    [[nodiscard]] bool Ended() const { return WaitForSingleObject(process_, 0) == WAIT_OBJECT_0; }

    [[nodiscard]] DWORD ExitCode() const {
        DWORD code = STILL_ACTIVE;
        GetExitCodeProcess(process_, &code);
        return code;
    }

private:
    HANDLE in_{};
    HANDLE out_{};
    HANDLE process_{};
    std::thread reading_;
    std::mutex mutex_;
    std::string said_;
};

// This user's token as a sandbox hands it on: the same person, low integrity.
class LowIntegrity {
public:
    LowIntegrity() {
        HANDLE own = nullptr;
        Require(OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &own) != FALSE,
                "this program's token");
        const BOOL copied = DuplicateTokenEx(own, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation,
                                             TokenPrimary, &token_);
        CloseHandle(own);
        Require(copied != FALSE, "a copy of it");

        SID low{SID_REVISION, 1, SECURITY_MANDATORY_LABEL_AUTHORITY, {SECURITY_MANDATORY_LOW_RID}};
        TOKEN_MANDATORY_LABEL label{{&low, SE_GROUP_INTEGRITY}};
        Require(SetTokenInformation(token_, TokenIntegrityLevel, &label, sizeof(label)) != FALSE,
                "with low integrity");
    }

    ~LowIntegrity() { CloseHandle(token_); }

    LowIntegrity(const LowIntegrity&) = delete;
    LowIntegrity& operator=(const LowIntegrity&) = delete;

    [[nodiscard]] HANDLE Token() const { return token_; }

private:
    HANDLE token_{};
};

// The result of the request with this number, while the window keeps ticking.
reader::Value ResultOf(Tray& tray, AgentProcess& agent, const int id) {
    const std::string start = std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},", id);
    std::string line;
    Require(tray.TickUntil(
                [&] {
                    const std::string said = agent.Said();
                    const std::size_t at = said.find(start);
                    if (at == std::string::npos) return false;
                    const std::size_t end = said.find('\n', at);
                    if (end == std::string::npos) return false;
                    line = said.substr(at, end - at);
                    return true;
                },
                10'000),
            std::format("request {} is answered: {}", id, agent.Said()));
    reader::Limits limits;
    limits.max_depth = 32;
    limits.max_string_bytes = 128 * 1024;
    limits.max_bytes = 256 * 1024;
    const auto parsed = reader::Parse(line, limits);
    Require(parsed.value.has_value(), "in JSON: " + line);
    return At(*parsed.value, "result");
}

std::string CallLine(const int id, const std::string& tool, const std::string& arguments = "{}") {
    return std::format(
        "{{\"jsonrpc\":\"2.0\",\"id\":{},\"method\":\"tools/call\",\"params\":{{"
        "\"name\":\"{}\",\"arguments\":{}}}}}",
        id, tool, arguments);
}

void TestAgentAgainstTheTray() {
    Tray tray;
    AgentProcess agent(tray.name);
    agent.Say(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"t\",\"version\":\"1\"}}}");
    Require(At(ResultOf(tray, agent, 1), "protocolVersion").text == "2025-11-25", "it opens");
    agent.Say("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");

    const auto call = [&](const int id, const std::string& tool,
                          const std::string& arguments = "{}") {
        agent.Say(CallLine(id, tool, arguments));
        const reader::Value result = ResultOf(tray, agent, id);
        return std::pair{At(result, "isError").boolean,
                         ReadJson(At(At(result, "content").items.at(0), "text").text)};
    };
    auto [failed, status] = call(2, "gtg_status");
    Require(!failed && At(status, "state").text == "armed", "the guard is on");
    Require(At(At(status, "versions"), "older").text == "gtg",
            "the stand-in says it is 0.0.0, and the agent hears that it is older");

    auto [refused, why] = call(3, "gtg_try", "{\"working_limit_w\":700,\"minutes\":5}");
    Require(refused && At(why, "error").text == "outside_range", "the person's range holds");
    Require(why.Find("versions") == nullptr, "and hears it once");
    auto [failed_try, trial] = call(4, "gtg_try", "{\"working_limit_w\":300,\"minutes\":5}");
    Require(!failed_try && TheWorld().LimitWatts() == 300, "the card is at the trial's limit");
    auto [failed_again, running] = call(5, "gtg_status");
    Require(!failed_again && At(At(running, "trial"), "working_limit_w").integer == 300 &&
                At(At(running, "trial"), "saved_limit_w").integer == 350,
            "a trial runs, and the saved limit is known");
    Require(tray.desk.config.normal_power_w == 350, "nothing is saved");

    // Protection wins over the agent, and the agent is told.
    TheWorld().temperature = 90;
    Require(tray.TickUntil([&] { return tray.desk.worker.Snapshot().safe_latched; }), "it trips");
    tray.LetTimePass();
    auto [held, reason] = call(6, "gtg_apply", "{\"working_limit_w\":400}");
    Require(held && At(reason, "error").text == "held" && TheWorld().LimitWatts() == 250,
            "nothing it asks for gets past a hold");
    auto [early, not_yet] = call(7, "gtg_restore");
    Require(early && At(not_yet, "error").text == "not_cool_yet", "nor does the button");

    // The client closes its end, and the program goes.
    const ULONGLONG closed = GetTickCount64();
    agent.CloseIn();
    Require(tray.TickUntil([&] { return agent.Ended(); }), "it ends with its client");
    Require(GetTickCount64() - closed < 2'000 && agent.ExitCode() == 0, "at once");
}

// The agent goes in the middle of a trial. The limit is GTG's to put back.
void TestAgentGoesDuringATrial() {
    Tray tray;
    {
        AgentProcess agent(tray.name);
        agent.Say(
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
            "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{}}}");
        agent.Say(CallLine(2, "gtg_try", "{\"working_limit_w\":300,\"minutes\":1}"));
        Require(!At(ResultOf(tray, agent, 2), "isError").boolean,
                "a trial of a minute: " + agent.Said());
    }
    tray.TickFor(300);
    const auto trial = tray.desk.worker.Snapshot().trial;
    Require(trial && trial->remaining_ms <= 60'000 && trial->remaining_ms > 40'000,
            "the trial's end is with GTG, not with the agent");
    Require(TheWorld().LimitWatts() == 300, "until then it runs on");
    (void)tray.Ok(Ask(Operation::Revert));
    Require(tray.TickUntil([] { return TheWorld().LimitWatts() == 350; }),
            "the saved limit is back");
}

// GTG closes for an update and comes back, while an agent asks.
void TestAgentWaitsOutAnUpdate() {
    const std::wstring name =
        std::format(L"Local\\gtg-agent-tests-update-{}", GetCurrentProcessId());
    SetEnvironmentVariableW(L"GTG_MCP_TEST_UPDATE", name.c_str());
    HANDLE update = CreateMutexW(nullptr, TRUE, name.c_str());
    Require(update != nullptr, "the script's mutex");
    Tray tray{Permissions{}};
    AgentProcess agent(tray.name);
    SetEnvironmentVariableW(L"GTG_MCP_TEST_UPDATE", nullptr);

    agent.Say(
        "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{}}}");
    (void)ResultOf(tray, agent, 0);
    agent.Say(CallLine(1, "gtg_status"));
    tray.TickFor(1'000);
    Require(agent.Said().find("\"id\":1,") == std::string::npos, "it waits: " + agent.Said());
    tray.access.Allow(Everything());
    Require(!At(ResultOf(tray, agent, 1), "isError").boolean &&
                agent.Said().find("armed") != std::string::npos,
            "and answers once GTG is back: " + agent.Said());

    // A change is not kept for later.
    tray.access.Allow({});
    const ULONGLONG from = GetTickCount64();
    agent.Say(CallLine(2, "gtg_try", "{\"working_limit_w\":300}"));
    const auto refused = ResultOf(tray, agent, 2);
    Require(At(refused, "isError").boolean && GetTickCount64() - from < 1'000 &&
                agent.Said().find("\\\"updating\\\"") != std::string::npos,
            "it says why at once: " + agent.Said());
    tray.access.Allow(Everything());
    tray.TickFor(600);
    Require(TheWorld().LimitWatts() == 350, "and never does it");

    // Closed without an update: said at once.
    tray.access.Allow({});
    CloseHandle(update);
    const ULONGLONG closed = GetTickCount64();
    agent.Say(CallLine(3, "gtg_hosts"));
    Require(At(ResultOf(tray, agent, 3), "isError").boolean && GetTickCount64() - closed < 1'000,
            "without an update nothing is waited for");
}

void TestSetupFromACommandLine() {
    Tray tray;
    const auto said = [&](const wchar_t* arguments) {
        AgentProcess once(tray.name, arguments);
        Require(tray.TickUntil([&] { return once.Ended(); }, 8'000) && once.ExitCode() == 0,
                "it ends by itself");
        Sleep(50);
        return once.Said();
    };
    std::string version = said(L"--version");
    version.resize(version.find_last_not_of("\r\n") + 1);
    Require(said(L"--setup") == GuideText(Utf8(AgentProgramUnderTest().native()), version),
            "the guide that GTG writes, with the program's own path");
}

// The tool where an update source hands it out, while a GTG runs elsewhere. The
// stand-in for GTG is a copy of the tool itself, under a name no other run has.
void TestSetupFromAnUpdateSource() {
    const Folder source(L"source");
    const Folder home(L"home");
    const std::wstring gtg = std::format(L"gtg-stand-in-{}.exe", GetCurrentProcessId());
    const auto handed_out = source.path / kAgentProgramName;
    const auto beside = home.path / kAgentProgramName;
    copy_file(AgentProgramUnderTest(), handed_out);
    copy_file(AgentProgramUnderTest(), beside);
    copy_file(AgentProgramUnderTest(), home.path / gtg);
    Plant(source.path / gtg::mcp::kUpdateListName, "{}");

    const auto setup = [](const std::filesystem::path& program) {
        AgentProcess once(L"nobody", L"--setup", program);
        const ULONGLONG deadline = GetTickCount64() + 8'000;
        while (!once.Ended() && GetTickCount64() < deadline)
            Sleep(5);
        Require(once.Ended() && once.ExitCode() == 0, "it ends by itself");
        Sleep(50);
        return once.Said();
    };
    const std::string own_path = Utf8(handed_out.native());
    const std::string there = Utf8(beside.native());

    SetEnvironmentVariableW(L"GTG_MCP_TEST_PROGRAM", gtg.c_str());
    {
        AgentProcess running(L"nobody", {}, home.path / gtg);
        Require(gtg::mcp::RunningProgram(gtg.c_str()) == home.path / gtg, "it is found by name");
        const std::string text = setup(handed_out);
        Require(text.starts_with("> **Do not set up this copy"), "it says so first: " + text);
        Require(text.find("\"" + there + "\" --json gtg_status") != std::string::npos,
                "the steps name the copy beside the GTG that runs");
        Require(text.find("\"" + own_path + "\"") == std::string::npos, "and never this one");
        Require(!setup(beside).starts_with(">"), "that copy has nothing to warn about");
    }
    const std::string alone = setup(handed_out);
    SetEnvironmentVariableW(L"GTG_MCP_TEST_PROGRAM", nullptr);
    Require(alone.find("No running GTG was found") != std::string::npos &&
                alone.find(there) == std::string::npos,
            "without a GTG it does not make up a folder: " + alone);
}

// The tool in a sandbox, which may neither reach GTG's pipe nor, on newer
// Windows, see that GTG runs.
void TestFromASandbox() {
    const LowIntegrity low;
    const auto ask = [&](const std::wstring& pipe, const auto& wait) {
        AgentProcess once(pipe, L"--json gtg_status", AgentProgramUnderTest(), low.Token());
        Require(wait([&] { return once.Ended(); }), "it ends by itself");
        Sleep(50);
        return ReadJson(once.Said());
    };
    const auto just_wait = [](const std::function<bool()>& ended) {
        return WaitFor(ended, 8'000);
    };

    // No pipe, and a GTG that runs: the stand-in is a copy of the tool, under a
    // name no other run has.
    {
        const Folder home(L"sandbox");
        const std::wstring gtg = std::format(L"gtg-unseen-{}.exe", GetCurrentProcessId());
        copy_file(AgentProgramUnderTest(), home.path / gtg);
        AgentProcess running(L"nobody", {}, home.path / gtg);
        Require(gtg::mcp::ProgramRuns(gtg.c_str()) == true, "it runs");
        SetEnvironmentVariableW(L"GTG_MCP_TEST_PROGRAM", gtg.c_str());
        const auto status = ask(PipeName(L"unseen"), just_wait);
        SetEnvironmentVariableW(L"GTG_MCP_TEST_PROGRAM", nullptr);
        const std::string& word = At(status, "gtg").text;
        std::cout << "       (a sandbox here says: " << word << ")\n";
        Require(word != "not_running" && IsNull(status, "protected"),
                "a GTG it cannot see is not called closed");
        Require(At(status, "message").text.find("Nothing protects") == std::string::npos,
                "nor the card unprotected");
    }

    // A pipe it may not open.
    Tray tray;
    const auto refused = ask(tray.name, [&](const std::function<bool()>& ended) {
        return tray.TickUntil(ended, 8'000);
    });
    Require(At(refused, "error").text == "no_access", "Windows does not let it in");
    Require(At(refused, "message").text.find("sandbox") != std::string::npos, "and it says why");
}

void TestOneCallFromACommandLine() {
    Tray tray;
    {
        AgentProcess once(tray.name, L"--json gtg_try working_limit_w=300 minutes=2");
        Require(tray.TickUntil([&] { return once.Ended(); }, 8'000), "it ends by itself");
        Require(once.ExitCode() == 0 && TheWorld().LimitWatts() == 300, "done: " + once.Said());
    }
    {
        AgentProcess once(tray.name, L"--json gtg_try working_limit_w=100");
        Require(tray.TickUntil([&] { return once.Ended(); }, 8'000), "it ends by itself");
        Require(once.ExitCode() == 1, "a refusal is an exit code too");
        Require(once.Said().find("outside_range") != std::string::npos, "and says why");
    }
    for (const wchar_t* wrong : {L"--json", L"--json gtg_nothing", L"--json gtg_try watts",
                                 L"--json gtg_try working_limit_w=low", L"--what"}) {
        AgentProcess once(tray.name, wrong);
        Require(tray.TickUntil([&] { return once.Ended(); }, 8'000) && once.ExitCode() == 2,
                "a wrong command line is told how to do it");
    }
}

}  // namespace

int main(const int argc, char** argv) {
    const std::vector<std::pair<std::string, std::function<void()>>> tests{
        {"RequestBytes", TestRequestBytes},
        {"Permissions", TestPermissions},
        {"Range", TestRange},
        {"SameCheckAsTheWindow", TestSameCheckAsTheWindow},
        {"WhileHeld", TestWhileHeld},
        {"WhenItCannot", TestWhenItCannot},
        {"StopsProtection", TestStopsProtection},
        {"Revert", TestRevert},
        {"WhileGtgIsUpdated", TestWhileGtgIsUpdated},
        {"PipeAnswers", TestPipeAnswers},
        {"ClientBeforeTheThread", TestClientBeforeTheThread},
        {"ManyClientsAtOnce", TestManyClientsAtOnce},
        {"SilentClients", TestSilentClients},
        {"Garbage", TestGarbage},
        {"NobodyAnswers", TestNobodyAnswers},
        {"WhoMayConnect", TestWhoMayConnect},
        {"AskerIsNotImpersonated", TestAskerIsNotImpersonated},
        {"NamesAreCleaned", TestNamesAreCleaned},
        {"StatusWords", TestStatusWords},
        {"OneTimeForOneReading", TestOneTimeForOneReading},
        {"ReadingsOfOneLook", TestReadingsOfOneLook},
        {"FpsOfNow", TestFpsOfNow},
        {"FpsWords", TestFpsWords},
        {"HostsListIsWhole", TestHostsListIsWhole},
        {"HostsKeepTheirIds", TestHostsKeepTheirIds},
        {"HostsReadings", TestHostsReadings},
        {"NeverClaimsProtection", TestNeverClaimsProtection},
        {"Journal", TestJournal},
        {"NothingAllowedNoPipe", TestNothingAllowedNoPipe},
        {"TimesThroughThePipe", TestTimesThroughThePipe},
        {"TryAndRevert", TestTryAndRevert},
        {"ApplyAndPutBack", TestApplyAndPutBack},
        {"AProposalIsNotPutBack", TestAProposalIsNotPutBack},
        {"RevokedDuringATrial", TestRevokedDuringATrial},
        {"HeldAndRestored", TestHeldAndRestored},
        {"RefusedWrite", TestRefusedWrite},
        {"PersonAndAgent", TestPersonAndAgent},
        {"TopAppsWait", TestTopAppsWait},
        {"AnOldToolReadsEveryAnswer", TestAnOldToolReadsEveryAnswer},
        {"TrialsAroundAnUpdate", TestTrialsAroundAnUpdate},
        {"GuideText", TestGuideText},
        {"WhereToSetUpFrom", TestWhereToSetUpFrom},
        {"SetupText", TestSetupText},
        {"GuideFile", TestGuideFile},
        {"AgentAgainstTheTray", TestAgentAgainstTheTray},
        {"AgentGoesDuringATrial", TestAgentGoesDuringATrial},
        {"AgentWaitsOutAnUpdate", TestAgentWaitsOutAnUpdate},
        {"SetupFromACommandLine", TestSetupFromACommandLine},
        {"SetupFromAnUpdateSource", TestSetupFromAnUpdateSource},
        {"FromASandbox", TestFromASandbox},
        {"OneCallFromACommandLine", TestOneCallFromACommandLine},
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
