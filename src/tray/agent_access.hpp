#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "agent/journal.hpp"
#include "agent/policy.hpp"
#include "agent/server.hpp"
#include "protection/local_protection_worker.hpp"
#include "tray/agent_answers.hpp"

// Agents on the Tray's side: takes what the pipe received, asks the policy,
// and answers from what the window has or hands the change to the protection
// worker, which is the only writer. Everything here runs on the UI thread's
// 200 ms tick and waits for nothing.
namespace gtg::tray {

// What GTG's window has and does. The main dialog is one; the end-to-end test
// has its own.
class AgentDesk {
public:
    // `before_agent` and `since_change_ms` are filled in by the caller;
    // `change_running` says a change of the person's is with the worker.
    [[nodiscard]] virtual agent::Situation AgentSituation() = 0;
    [[nodiscard]] virtual agent_answers::Readings AgentReadings() = 0;
    [[nodiscard]] virtual std::string AgentVersion() = 0;
    // The apps, once a sweep has them; nothing until then.
    [[nodiscard]] virtual std::optional<std::string> AgentTopApps() = 0;
    [[nodiscard]] virtual std::string AgentHosts(std::uint64_t now_ms) = 0;
    [[nodiscard]] virtual protection::LocalProtectionWorker& AgentWorker() = 0;
    // An agent's settings are in force: the window shows them as its own.
    virtual void AgentApplied(const protection::LocalProtectionWorker::ApplyCompletion& done) = 0;

protected:
    ~AgentDesk() = default;
};

class AgentAccess {
public:
    explicit AgentAccess(AgentDesk& desk, agent::Server::Options options = {})
        : desk_(desk), options_(std::move(options)) {}

    ~AgentAccess() { Stop(); }

    AgentAccess(const AgentAccess&) = delete;
    AgentAccess& operator=(const AgentAccess&) = delete;

    // What the person allows, from now on. Nothing allowed: no pipe and no
    // thread. Without Tune, a running trial ends.
    void Allow(const agent::Permissions& allowed);

    [[nodiscard]] const agent::Permissions& Allowed() const noexcept { return allowed_; }

    // The pipe is up. When it is not although something is allowed, the last
    // Win32 error says why; it is tried again every few seconds.
    [[nodiscard]] bool Listening() const noexcept { return server_.Running(); }

    [[nodiscard]] unsigned long Problem() const noexcept { return problem_; }

    void Tick(std::uint64_t now_ms);
    // At exit, before the worker stops: a stopping worker ends the trial.
    void Stop() noexcept;

    // Somebody asked for the apps a moment ago, so the sampler keeps its
    // table: asking again a second later then costs no new start.
    [[nodiscard]] bool WantsTopApps(std::uint64_t now_ms) const noexcept;

    // A change is with the worker, and its answer is awaited here.
    [[nodiscard]] bool ChangeRunning() const noexcept { return pending_.has_value(); }

    // No change is under way and none was made so lately that what the worker
    // publishes may not show it yet. An update asks this before GTG restarts:
    // a trial that has just begun would end with GTG.
    [[nodiscard]] bool Quiet(std::uint64_t now_ms) const noexcept;

    // The person applied settings in the window. What an agent replaced before
    // that is no longer anything to go back to.
    void PersonApplied(const ProtectionConfig& before, const ProtectionConfig& after);

private:
    using Worker = protection::LocalProtectionWorker;

    struct Pending {
        agent::Ask ask;
        agent::Decision decision;
        ProtectionConfig before;
        std::uint64_t started_ms{};
        std::uint64_t trial{};  // the trial being ended
    };

    void Observe();
    void Handle(const agent::Ask& ask, std::uint64_t now_ms);
    void Answer(const agent::Ask& ask, std::uint64_t now_ms);
    void Begin(const agent::Ask& ask, const agent::Decision& decision,
               const ProtectionConfig& saved, std::uint64_t now_ms);
    void Finish(std::uint64_t now_ms);
    void Applied(const Pending& pending, const Worker::ApplyCompletion& done);
    void ServeTopApps(std::uint64_t now_ms);
    void Refuse(const agent::Ask& ask, std::string_view code, std::string_view message,
                std::uint64_t now_ms);
    void Done(const agent::Ask& ask, std::string json);
    // Every answer leaves here, with this GTG's version in it.
    void Send(std::uint64_t ask, agent::Result result, std::string json);
    void StartListening(std::uint64_t now_ms);

    AgentDesk& desk_;
    agent::Server::Options options_;
    agent::Server server_;
    agent::Permissions allowed_;
    unsigned long problem_{};
    std::uint64_t last_start_ms_{};
    bool start_tried_{};

    agent::Journal journal_;
    std::optional<Pending> pending_;
    std::uint64_t last_change_ms_{};
    bool changed_once_{};
    std::optional<ProtectionConfig> before_agent_;

    struct TopAppsAsk {
        std::uint64_t id{};
        std::uint64_t deadline_ms{};
    };

    std::vector<TopAppsAsk> top_apps_;
    std::uint64_t top_apps_asked_ms_{};
    bool top_apps_wanted_{};

    agent_answers::UtcOfReading card_time_;
    agent_answers::UtcOfReading fps_time_;

    // The worker as last seen, to notice what happened between two ticks.
    std::optional<protection::WorkerSnapshot> seen_;
    std::string trial_ends_because_;
    bool agent_restored_{};

    // The last refusal written to the log: the same one again within a few
    // seconds is counted instead.
    std::wstring last_refusal_;
    std::uint64_t last_refusal_ms_{};
    unsigned int refusals_not_logged_{};
};

}  // namespace gtg::tray
