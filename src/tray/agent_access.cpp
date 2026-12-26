#include "tray/agent_access.hpp"

#include <chrono>
#include <format>
#include <string_view>
#include <utility>

#include "logging/logger.hpp"

namespace gtg::tray {
namespace {

using agent::Operation;
using agent::Step;

constexpr std::uint64_t kListenAgainMs = 5'000;
constexpr std::uint64_t kTopAppsKeptMs = 10'000;
constexpr std::uint64_t kSameRefusalMs = 10'000;
// An end that has to wait for the card to cool is answered as such.
constexpr std::uint64_t kTrialEndWaitMs = 3'000;

std::wstring_view ToolName(const Operation operation) noexcept {
    switch (operation) {
        case Operation::Status:
            return L"gtg_status";
        case Operation::TopApps:
            return L"gtg_top_apps";
        case Operation::Hosts:
            return L"gtg_hosts";
        case Operation::Events:
            return L"gtg_events";
        case Operation::Try:
            return L"gtg_try";
        case Operation::Apply:
            return L"gtg_apply";
        case Operation::Revert:
            return L"gtg_revert";
        case Operation::Restore:
            return L"gtg_restore";
    }
    return L"unknown";
}

std::wstring Widen(const std::string_view ascii) {
    return {ascii.begin(), ascii.end()};
}

std::wstring Who(const agent::Caller& caller) {
    return std::format(L"pid={} image={}", caller.pid,
                       caller.image.empty() ? L"unknown" : caller.image);
}

std::wstring Describe(const ProtectionConfig& config) {
    return std::format(L"working={} W safe={} W trigger={} C auto_restore={}",
                       config.normal_power_w, config.safe_power_w, config.trigger_temperature_c,
                       config.auto_restore);
}

bool SameSettings(const ProtectionConfig& a, const ProtectionConfig& b) noexcept {
    return a.normal_power_w == b.normal_power_w && a.safe_power_w == b.safe_power_w &&
           a.trigger_temperature_c == b.trigger_temperature_c && a.auto_restore == b.auto_restore;
}

}  // namespace

void AgentAccess::Allow(const agent::Permissions& allowed) {
    const bool changed = allowed != allowed_;
    allowed_ = allowed;
    if (changed) {
        logging::Info(std::format(
            L"agent access: read={} tune={} range={}-{} W protect={} release={}", allowed.read,
            allowed.tune, allowed.minimum_w, allowed.maximum_w, allowed.protect, allowed.release));
    }
    if (!allowed.tune) {
        auto& worker = desk_.AgentWorker();
        const bool starting = pending_ && pending_->decision.step == Step::Try;
        if (starting || worker.Snapshot().trial) {
            trial_ends_because_ = "permission_withdrawn";
            worker.RequestTrialEnd();
        }
    }
    if (!allowed.Any()) {
        server_.Stop();
        top_apps_.clear();
        top_apps_wanted_ = false;
        problem_ = 0;
        start_tried_ = false;
    }
}

void AgentAccess::Stop() noexcept {
    server_.Stop();
    top_apps_.clear();
}

bool AgentAccess::WantsTopApps(const std::uint64_t now_ms) const noexcept {
    return top_apps_wanted_ && (!top_apps_.empty() || now_ms - top_apps_asked_ms_ < kTopAppsKeptMs);
}

bool AgentAccess::Quiet(const std::uint64_t now_ms) const noexcept {
    return !pending_ && (!changed_once_ || now_ms - last_change_ms_ >= agent::kBetweenChangesMs);
}

void AgentAccess::PersonApplied(const ProtectionConfig& before, const ProtectionConfig& after) {
    before_agent_.reset();
    if (trial_ends_because_.empty()) trial_ends_because_ = "person_applied";
    if (SameSettings(before, after)) return;
    agent::Event event;
    event.kind = agent::Event::Kind::SettingsChanged;
    event.by = agent::Event::By::Person;
    event.before = before;
    event.after = after;
    journal_.Add(std::move(event));
}

void AgentAccess::StartListening(const std::uint64_t now_ms) {
    if (!allowed_.Any() || server_.Running()) return;
    if (start_tried_ && now_ms - last_start_ms_ < kListenAgainMs) return;
    const bool first = !start_tried_;
    start_tried_ = true;
    last_start_ms_ = now_ms;
    unsigned long error = 0;
    if (server_.Start(options_, error)) {
        logging::Info(L"agent access: listening");
        problem_ = 0;
        return;
    }
    // Said once per reason, not every five seconds.
    if (first || error != problem_) {
        logging::Warning(
            std::format(L"agent access: the pipe could not be opened; win32={}", error));
    }
    problem_ = error;
}

void AgentAccess::Tick(const std::uint64_t now_ms) {
    StartListening(now_ms);
    Finish(now_ms);
    Observe();
    while (auto ask = server_.Take())
        Handle(*ask, now_ms);
    ServeTopApps(now_ms);
}

// What the worker did since the last tick, for gtg_events.
void AgentAccess::Observe() {
    const protection::WorkerSnapshot now = desk_.AgentWorker().Snapshot();
    if (!now.running || !now.nvml_ready) {
        // A worker that starts again counts from the start.
        seen_.reset();
        return;
    }
    if (!seen_) {
        seen_ = now;
        return;
    }
    const protection::WorkerSnapshot before = std::exchange(*seen_, now);
    const ProtectionConfig saved = desk_.AgentSituation().saved;
    const bool tripped = now.trip_sequence > before.trip_sequence;

    if (tripped) {
        agent::Event trip;
        trip.kind = agent::Event::Kind::Trip;
        trip.why = agent::Word(now.last_trip_reason);
        trip.temperature_c = now.temperature_c;
        trip.limit_w = saved.safe_power_w;
        journal_.Add(std::move(trip));
    }

    const bool trial_gone =
        before.trial && (!now.trial || now.trial->sequence != before.trial->sequence);
    if (trial_gone) {
        agent::Event ended;
        ended.kind = agent::Event::Kind::TrialEnded;
        ended.temperature_c = now.temperature_c;
        if (now.trial) {
            ended.why = "replaced";
            ended.limit_w = now.trial->working_power_w;
        } else if (tripped || now.safe_latched) {
            ended.why = "trip";
            ended.limit_w = saved.safe_power_w;
        } else {
            ended.why = trial_ends_because_.empty() ? "time_was_up" : trial_ends_because_;
            ended.limit_w = saved.normal_power_w;
        }
        journal_.Add(std::move(ended));
    }
    if (!now.trial && !pending_) trial_ends_because_.clear();

    if (before.safe_latched && !now.safe_latched &&
        (now.state == ProtectionState::Armed || now.state == ProtectionState::MonitorOnly)) {
        // The worker answers just before it publishes, so its answer may still
        // be waiting for the next tick.
        const bool asked = pending_ && pending_->decision.step == Step::Restore;
        const bool by_agent = std::exchange(agent_restored_, false) || asked;
        agent::Event restore;
        restore.kind = agent::Event::Kind::Restore;
        restore.by = by_agent             ? agent::Event::By::Agent
                     : saved.auto_restore ? agent::Event::By::GtgOrPerson
                                          : agent::Event::By::Person;
        restore.temperature_c = now.temperature_c;
        restore.limit_w = saved.normal_power_w;
        journal_.Add(std::move(restore));
    }
}

void AgentAccess::Handle(const agent::Ask& ask, const std::uint64_t now_ms) {
    agent::Situation now = desk_.AgentSituation();
    now.before_agent = before_agent_;
    now.change_running = now.change_running || pending_.has_value();
    if (changed_once_) now.since_change_ms = now_ms - last_change_ms_;

    const agent::Decision decision = agent::Decide(ask.request, allowed_, now);
    if (decision.step == Step::Refuse) {
        Refuse(ask, decision.code, decision.message, now_ms);
    } else if (decision.step == Step::Answer) {
        Answer(ask, now_ms);
    } else {
        Begin(ask, decision, now.saved, now_ms);
    }
}

void AgentAccess::Answer(const agent::Ask& ask, const std::uint64_t now_ms) {
    switch (ask.request.operation) {
        case Operation::TopApps:
            top_apps_.push_back({ask.id, now_ms + agent::DeadlineMs(Operation::TopApps)});
            top_apps_asked_ms_ = now_ms;
            top_apps_wanted_ = true;
            return;
        case Operation::Hosts:
            Done(ask, desk_.AgentHosts(now_ms));
            return;
        case Operation::Events:
            Done(ask, agent::EventsJson(journal_));
            return;
        default:
            break;
    }

    const protection::WorkerSnapshot worker = desk_.AgentWorker().Snapshot();
    agent_answers::StatusView view;
    view.version = desk_.AgentVersion();
    view.now = desk_.AgentSituation();
    view.allowed = allowed_;
    view.card = desk_.AgentReadings();
    const auto utc =
        std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
    view.captured_at = card_time_.At(view.card.taken, utc);
    if (view.card.fps) view.fps_captured_at = fps_time_.At(view.card.fps->taken, utc);
    view.trial = worker.trial;
    view.last_trip = worker.last_trip_reason;
    Done(ask, agent_answers::StatusJson(view));
}

void AgentAccess::Begin(const agent::Ask& ask, const agent::Decision& decision,
                        const ProtectionConfig& saved, const std::uint64_t now_ms) {
    Worker& worker = desk_.AgentWorker();
    Pending pending{ask, decision, saved, now_ms, 0};
    bool taken = true;
    switch (decision.step) {
        case Step::Try:
            taken = worker.RequestApply(decision.config, decision.trial_ms);
            break;
        case Step::Apply:
            taken = worker.RequestApply(decision.config);
            break;
        case Step::Restore:
            taken = worker.RequestPermittedRestore();
            break;
        case Step::EndTrial: {
            const auto trial = worker.Snapshot().trial;
            pending.trial = trial ? trial->sequence : 0;
            trial_ends_because_ = "reverted";
            worker.RequestTrialEnd();
            break;
        }
        case Step::Refuse:
        case Step::Answer:
            return;
    }
    if (!taken) {
        Refuse(ask, "busy", "The protection worker has a change in hand. Try again.", now_ms);
        return;
    }
    if (decision.step == Step::Apply) trial_ends_because_ = "agent_applied";
    // Ending a trial makes way for the next one; it does not count as a change.
    if (decision.step != Step::EndTrial) {
        last_change_ms_ = now_ms;
        changed_once_ = true;
    }
    pending_ = std::move(pending);
}

// The worker's answer to the change in hand. The client may have gone by then;
// what was done is logged and recorded all the same.
void AgentAccess::Finish(const std::uint64_t now_ms) {
    if (!pending_) return;
    Worker& worker = desk_.AgentWorker();

    if (pending_->decision.step == Step::EndTrial) {
        const auto trial = worker.Snapshot().trial;
        const bool over = !trial || trial->sequence != pending_->trial;
        if (!over && worker.IsRunning() && now_ms - pending_->started_ms < kTrialEndWaitMs) return;
        const Pending pending = *std::exchange(pending_, std::nullopt);
        const ProtectionConfig saved = desk_.AgentSituation().saved;
        logging::Info(std::format(L"agent gtg_revert: trial ended={} saved limit={} W {}", over,
                                  saved.normal_power_w, Who(pending.ask.caller)));
        std::string json;
        agent::json::Object root(json);
        root.Bool("done", over);
        root.Text("result", over ? "trial_ended" : "waiting_for_the_card_to_cool");
        root.Integer("working_limit_w", saved.normal_power_w);
        if (!over) {
            root.Text("note",
                      "The trial is over. The saved limit is higher and comes back as soon as the "
                      "card is below its trigger band.");
        }
        root.Close();
        Done(pending.ask, std::move(json));
        return;
    }

    if (pending_->decision.step == Step::Restore) {
        const auto outcome = worker.TakePermittedRestore();
        if (!outcome && worker.IsRunning()) return;
        const Pending pending = *std::exchange(pending_, std::nullopt);
        if (outcome == Worker::PermittedRestore::Restored) {
            agent_restored_ = seen_ && seen_->safe_latched;  // not recorded yet
            logging::Info(std::format(L"agent gtg_restore: restored to {} W {}",
                                      pending.before.normal_power_w, Who(pending.ask.caller)));
            std::string json;
            agent::json::Object root(json);
            root.Bool("done", true);
            root.Text("result", "restored");
            root.Integer("working_limit_w", pending.before.normal_power_w);
            root.Close();
            Done(pending.ask, std::move(json));
        } else if (outcome == Worker::PermittedRestore::WriteFailed) {
            Refuse(pending.ask, "write_failed",
                   "The card did not take the limit. It is still held at safe power.", now_ms);
        } else {
            Refuse(pending.ask, "not_applied",
                   "The guard refused it: the card was no longer ready to be restored.", now_ms);
        }
        return;
    }

    auto done = worker.TakeApplyCompletion();
    if (!done && worker.IsRunning()) return;
    // As in the window: the worker may answer between the two reads and stop.
    if (!done) done = worker.TakeApplyCompletion();
    const Pending pending = *std::exchange(pending_, std::nullopt);
    if (!done) {
        Refuse(pending.ask, "not_ready", "The protection worker stopped before it answered.",
               now_ms);
        return;
    }
    switch (done->result.status) {
        case ApplyStatus::Applied:
        case ApplyStatus::AppliedNotSaved:
            Applied(pending, *done);
            return;
        case ApplyStatus::WriteFailed:
            Refuse(pending.ask, "write_failed",
                   done->result.safe_verified
                       ? "The card did not take the limit. It is held at safe power, verified; the "
                         "card must cool and be restored."
                       : "The card did not take the limit, and safe power could not be verified "
                         "either. GTG keeps retrying. Tell the person.",
                   now_ms);
            return;
        case ApplyStatus::Rejected:
            Refuse(pending.ask, "not_applied",
                   "The guard refused it: the card was held, near its trigger temperature, or its "
                   "temperature could not be read.",
                   now_ms);
            return;
    }
}

void AgentAccess::Applied(const Pending& pending, const Worker::ApplyCompletion& done) {
    const agent::Decision& decision = pending.decision;
    const bool saved = done.result.status == ApplyStatus::Applied && !done.trial;

    agent::Event event;
    event.by = agent::Event::By::Agent;
    if (done.trial) {
        event.kind = agent::Event::Kind::TrialStarted;
        event.limit_w = done.config.normal_power_w;
        if (allowed_.tune) trial_ends_because_.clear();
        journal_.Add(std::move(event));
    } else {
        const bool from_settled = desk_.AgentSituation().settled;
        desk_.AgentApplied(done);
        if (decision.puts_back) {
            before_agent_.reset();
        } else if (!before_agent_ && from_settled) {
            before_agent_ = pending.before;
        }
        if (!SameSettings(pending.before, done.config)) {
            event.kind = agent::Event::Kind::SettingsChanged;
            event.before = pending.before;
            event.after = done.config;
            journal_.Add(std::move(event));
        }
    }
    logging::Info(std::format(L"agent {}: before[{}] after[{}] trial_s={} saved={} {}",
                              ToolName(pending.ask.request.operation), Describe(pending.before),
                              Describe(done.config), done.trial ? decision.trial_ms / 1'000 : 0,
                              saved, Who(pending.ask.caller)));

    std::string json;
    agent::json::Object root(json);
    root.Bool("done", true);
    root.Text("result", done.trial ? "trying" : decision.puts_back ? "put_back" : "applied");
    root.Integer("working_limit_w", done.config.normal_power_w);
    if (done.trial) {
        root.Integer("saved_limit_w", pending.before.normal_power_w);
        root.Integer("ends_in_s", decision.trial_ms / 1'000);
    } else {
        agent::AppendSettings(root.Key("settings"), done.config);
    }
    root.Bool("saved", saved);
    if (done.trial) {
        root.Text("note",
                  "Written and read back. The saved limit comes back by itself at the end, on "
                  "gtg_revert, or if the card trips.");
    } else if (decision.stops_protection) {
        root.Text("note",
                  "Safe power now equals the working limit, so GTG only watches: it will not lower "
                  "the card when it gets hot.");
    } else if (!saved) {
        root.Text("note",
                  "In force, but it could not be saved: after a restart the old settings apply. "
                  "Tell the person.");
    }
    root.Close();
    Done(pending.ask, std::move(json));
}

void AgentAccess::ServeTopApps(const std::uint64_t now_ms) {
    if (top_apps_.empty()) {
        if (top_apps_wanted_ && !WantsTopApps(now_ms)) top_apps_wanted_ = false;
        return;
    }
    const auto json = desk_.AgentTopApps();
    if (json) {
        for (const TopAppsAsk& ask : top_apps_)
            Send(ask.id, agent::Result::Ok, *json);
        top_apps_.clear();
        return;
    }
    std::erase_if(top_apps_, [&](const TopAppsAsk& ask) { return now_ms >= ask.deadline_ms; });
}

void AgentAccess::Refuse(const agent::Ask& ask, const std::string_view code,
                         const std::string_view message, const std::uint64_t now_ms) {
    Send(ask.id, agent::Result::Refused, agent::json::Refusal(code, message));

    // A program that asks again and again must not push the guard's own lines
    // out of the log.
    const std::wstring line = std::format(
        L"agent {} refused: {} {}", ToolName(ask.request.operation), Widen(code), Who(ask.caller));
    if (line == last_refusal_ && now_ms - last_refusal_ms_ < kSameRefusalMs) {
        ++refusals_not_logged_;
        return;
    }
    logging::Info(refusals_not_logged_ == 0 ? line
                                            : std::format(L"{} (and {} like the one before)", line,
                                                          refusals_not_logged_));
    last_refusal_ = line;
    last_refusal_ms_ = now_ms;
    refusals_not_logged_ = 0;
}

void AgentAccess::Done(const agent::Ask& ask, std::string json) {
    Send(ask.id, agent::Result::Ok, std::move(json));
}

void AgentAccess::Send(const std::uint64_t ask, const agent::Result result, std::string json) {
    std::string version;
    agent::json::AppendText(version, desk_.AgentVersion());
    server_.Reply(ask, {result, agent::json::With(std::move(json), "gtg_version", version)});
}

}  // namespace gtg::tray
