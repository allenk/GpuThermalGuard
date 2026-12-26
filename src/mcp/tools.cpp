#include "mcp/tools.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cwchar>
#include <format>
#include <map>
#include <mutex>
#include <optional>

#include "agent/journal.hpp"
#include "agent/json_out.hpp"
#include "mcp/driver_log.hpp"
#include "mcp/setup.hpp"
#include "mcp/versions.hpp"
#include "peer/protocol.hpp"
#include "settings/settings.hpp"

namespace gtg::mcp {
namespace {

using agent::Operation;
using agent::Request;
using agent::Result;
using Status = PipeReply::Status;

constexpr std::int64_t kDefaultTrialMinutes = 10;
constexpr std::int64_t kDefaultMeasureSeconds = 10;

constexpr std::array kMeasureArguments{
    Argument{"seconds", "How long to watch the card. 10 if left out.", Argument::Kind::Integer, 1,
             600, false},
};

constexpr std::array kTryArguments{
    Argument{"working_limit_w",
             "The power limit to try, in watts, inside the range the person allows.",
             Argument::Kind::Integer, 1, agent::kMaximumWatts, true},
    Argument{"minutes", "How long, before the saved limit comes back. 10 if left out.",
             Argument::Kind::Integer, agent::kMinimumTrialSeconds / 60,
             agent::kMaximumTrialSeconds / 60, false},
};

constexpr std::array kApplyArguments{
    Argument{"working_limit_w",
             "The power limit in normal work, in watts. Needs \"Tune power\", and must be inside "
             "the range the person allows.",
             Argument::Kind::Integer, 1, agent::kMaximumWatts, false},
    Argument{"safe_power_w",
             "The power limit GTG holds the card to after it gets too hot, in watts. Needs "
             "\"Change protection\". Equal to the working limit, GTG only watches and never "
             "protects.",
             Argument::Kind::Integer, 1, agent::kMaximumWatts, false},
    Argument{"trigger_temperature_c",
             "The temperature at which GTG steps in, in degrees Celsius. Needs \"Change "
             "protection\".",
             Argument::Kind::Integer, 1, agent::kMaximumCelsius, false},
    Argument{"auto_restore",
             "Whether GTG goes back to the working limit by itself once the card has cooled. "
             "Needs \"Change protection\".",
             Argument::Kind::Boolean, 0, 1, false},
};

constexpr std::array kTools{
    Tool{"gtg_status",
         "GPU guard status",
         "The state of GPU Thermal Guard and of the NVIDIA card it protects: whether it protects "
         "right now, temperature, power and the power limit in force, whether the card is held at "
         "safe power and why, the saved settings, the card's own range, what the person allows an "
         "agent to do, and a trial that is running. `captured_at` is when GTG read the card's "
         "temperature, power, load and memory; the state of the guard is as of the answer. "
         "`displayed_fps` is the frame rate of the program in front, null when there is none, "
         "with `fps_captured_at` as its own time; `fps_kind` is `presented` when frames are "
         "counted as the program puts them up and not as they reach the screen. Works, with "
         "less, while GTG is closed. Start here.",
         {}},
    Tool{"gtg_top_apps",
         "Apps behind the load",
         "The apps that use the most GPU, video memory, processor, memory and network right now, "
         "each with its number of processes and the process ID of the largest. Takes a second or "
         "two.",
         {}},
    Tool{"gtg_hosts",
         "Paired hosts",
         "The other machines paired with this GTG and the readings each one last sent. `id` stays "
         "with a machine whatever it is called. The list is all of them only when "
         "`table_complete` is true; `status` says why it is not. A host that is `stale` says "
         "itself that its readings are old. `captured_at` is when GTG read the list, and "
         "`presence` and `heard_ms_ago` are as of `evaluated_at`.",
         {}},
    Tool{"gtg_events",
         "What happened",
         "Overheating trips, restores, trials and setting changes since GTG started, with who made "
         "each, and the GPU driver's errors and resets of the last 7 days from the Windows System "
         "log. A driver reset means the machine may be about to become unstable.",
         {}},
    Tool{"gtg_measure", "Measure the card",
         "Watches the card for a while and reports what it did: energy in joules, average and peak "
         "power, temperature, clocks, load, and how much of the time the power cap or heat held "
         "the clocks down. Start the job in the background first, then measure while it runs; the "
         "job's own speed is yours to read. Changes nothing and does not need GTG.",
         kMeasureArguments},
    Tool{"gtg_try", "Try a power limit",
         "Puts a power limit in force for a while without saving it. The saved limit comes back by "
         "itself when the time is up, on gtg_revert, or if the card gets too hot; a new trial "
         "replaces the one running. To find a job's sweet spot: for each limit, gtg_try, let the "
         "clocks and the temperature settle, run the job with gtg_measure beside it, and compare "
         "work done per second and per joule. GTG keeps protecting the card meanwhile.",
         kTryArguments, true, false},
    Tool{"gtg_apply", "Save settings",
         "Changes GTG's settings and saves them, as the person's own Save & Apply does. They stay "
         "after a restart. Give only what should change. Refused while the card is held at safe "
         "power, and never releases such a hold.",
         kApplyArguments, true, true},
    Tool{"gtg_revert",
         "Undo",
         "Ends a running trial, or else puts back the settings from before an agent first changed "
         "them.",
         {},
         true,
         false},
    Tool{"gtg_restore",
         "Release a hold",
         "Presses GTG's Restore button after the card was held at safe power for being too hot: "
         "the saved working limit comes back. Works only once the card has cooled for long enough, "
         "which nobody can waive, and never after a driver reset.",
         {},
         true,
         true},
};

ToolResult Done(std::string json) {
    return {std::move(json), false};
}

ToolResult Not(const std::string_view code, const std::string_view message) {
    return {agent::json::Refusal(code, message), true};
}

// The arguments given, checked, by name.
struct Given {
    std::map<std::string_view, std::int64_t, std::less<>> values;
    std::string problem;

    [[nodiscard]] std::int64_t Or(const std::string_view name, const std::int64_t other) const {
        const auto found = values.find(name);
        return found == values.end() ? other : found->second;
    }
};

Given Check(const Tool& tool, const update::json::Value* arguments) {
    using Kind = update::json::Value::Kind;
    Given given;
    if (arguments != nullptr && !arguments->IsObject()) {
        given.problem = "The arguments are not an object.";
        return given;
    }
    const std::size_t count = arguments != nullptr ? arguments->keys.size() : 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::string& name = arguments->keys[i];
        const update::json::Value& value = arguments->items[i];
        const auto known = std::find_if(tool.arguments.begin(), tool.arguments.end(),
                                        [&](const Argument& a) { return a.name == name; });
        if (known == tool.arguments.end()) {
            given.problem =
                std::format("{} takes no argument \"{}\".", tool.name,
                            peer::wire::EncodeUtf8(std::wstring(name.begin(), name.end()), 64));
            return given;
        }
        if (known->kind == Argument::Kind::Boolean) {
            if (value.kind != Kind::Bool) {
                given.problem = std::format("{} is true or false.", known->name);
                return given;
            }
            given.values[known->name] = value.boolean ? 1 : 0;
            continue;
        }
        if (!value.integer || *value.integer < known->lowest || *value.integer > known->highest) {
            given.problem = std::format("{} is a whole number from {} to {}.", known->name,
                                        known->lowest, known->highest);
            return given;
        }
        given.values[known->name] = *value.integer;
    }

    for (const Argument& argument : tool.arguments) {
        if (argument.required && !given.values.contains(argument.name)) {
            given.problem = std::format("{} needs {}.", tool.name, argument.name);
            return given;
        }
    }
    return given;
}

std::optional<double> Watts(const std::optional<unsigned int> milliwatts) {
    return milliwatts ? std::optional<double>(*milliwatts / 1'000.0) : std::nullopt;
}

constexpr std::string_view kNotRunning =
    "GTG is not running, or is older than this tool. Only the person can start it.";
constexpr std::string_view kNotOpened =
    "GTG is running, but the person has not opened it to agents. Only they can, in GTG's own "
    "window: tray icon menu > Agent access. A GTG without that item is older than this tool.";
constexpr std::string_view kNotAnswering =
    "GTG is running but does not answer agents: it may still be starting, or be older than this "
    "tool.";
constexpr std::string_view kCannotTell =
    "Whether GTG is running cannot be told from here: Windows does not show this program what else "
    "runs, as in a sandbox. That says nothing about GTG. Run gtg-mcp.exe with the person's own "
    "rights, outside the sandbox.";
constexpr std::string_view kUpdating =
    "GTG is being updated and comes back by itself, usually within a minute.";

struct Absence {
    std::string_view word;
    std::string_view message;
};

}  // namespace

std::span<const Tool> Tools::All() {
    return kTools;
}

const Tool* Tools::Find(const std::string_view name) {
    const auto tool = std::find_if(kTools.begin(), kTools.end(),
                                   [&](const Tool& each) { return each.name == name; });
    return tool == kTools.end() ? nullptr : &*tool;
}

std::string Tools::Definition(const Tool& tool) {
    std::string out;
    agent::json::Object root(out);
    root.Text("name", tool.name);
    root.Text("title", tool.title);
    root.Text("description", tool.description);
    {
        agent::json::Object schema(root.Key("inputSchema"));
        schema.Text("type", "object");
        if (!tool.arguments.empty()) {
            agent::json::Object properties(schema.Key("properties"));
            for (const Argument& argument : tool.arguments) {
                agent::json::Object property(properties.Key(argument.name));
                const bool number = argument.kind == Argument::Kind::Integer;
                property.Text("type", number ? "integer" : "boolean");
                property.Text("description", argument.description);
                if (number) {
                    property.Integer("minimum", argument.lowest);
                    property.Integer("maximum", argument.highest);
                }
                property.Close();
            }
            properties.Close();
        }
        std::string required;
        for (const Argument& argument : tool.arguments) {
            if (!argument.required) continue;
            if (!required.empty()) required.push_back(',');
            agent::json::AppendText(required, argument.name);
        }
        if (!required.empty()) schema.Key("required") += "[" + required + "]";
        schema.Bool("additionalProperties", false);
        schema.Close();
    }
    {
        agent::json::Object hints(root.Key("annotations"));
        hints.Bool("readOnlyHint", !tool.changes);
        if (tool.changes) {
            hints.Bool("destructiveHint", tool.destructive);
            hints.Bool("idempotentHint", true);
        }
        hints.Bool("openWorldHint", false);
        hints.Close();
    }
    root.Close();
    return out;
}

ToolResult Tools::Call(const Tool& tool, const update::json::Value* arguments,
                       const ToolContext& context) const {
    const Given given = Check(tool, arguments);
    if (!given.problem.empty()) return Not("invalid_argument", given.problem);

    Request request;
    if (tool.name == "gtg_status") return Status(context);
    if (tool.name == "gtg_events") return Events(context);
    if (tool.name == "gtg_measure") {
        return Measure(given.Or("seconds", kDefaultMeasureSeconds), context);
    }
    if (tool.name == "gtg_top_apps") {
        request.operation = Operation::TopApps;
    } else if (tool.name == "gtg_hosts") {
        request.operation = Operation::Hosts;
    } else if (tool.name == "gtg_revert") {
        request.operation = Operation::Revert;
    } else if (tool.name == "gtg_restore") {
        request.operation = Operation::Restore;
    } else if (tool.name == "gtg_try") {
        request.operation = Operation::Try;
        request.fields = agent::field::kWorkingLimit | agent::field::kSeconds;
        request.working_limit_w = static_cast<std::uint32_t>(given.Or("working_limit_w", 0));
        request.seconds =
            static_cast<std::uint32_t>(given.Or("minutes", kDefaultTrialMinutes) * 60);
    } else if (tool.name == "gtg_apply") {
        if (given.values.empty()) return Not("invalid_argument", "Give at least one setting.");
        request.operation = Operation::Apply;
        const auto set = [&](const std::string_view name, const std::uint32_t flag,
                             std::uint32_t& field) {
            const auto value = given.values.find(name);
            if (value == given.values.end()) return;
            request.fields |= flag;
            field = static_cast<std::uint32_t>(value->second);
        };
        set("working_limit_w", agent::field::kWorkingLimit, request.working_limit_w);
        set("safe_power_w", agent::field::kSafePower, request.safe_power_w);
        set("trigger_temperature_c", agent::field::kTrigger, request.trigger_c);
        set("auto_restore", agent::field::kAutoRestore, request.auto_restore);
    } else {
        return Not("unknown_tool", "This version does not have that tool.");
    }
    return Ask(request, context);
}

PipeReply Tools::Reach(const Request& request, const ToolContext& context) const {
    using Clock = std::chrono::steady_clock;
    constexpr auto kEvery = std::chrono::milliseconds(250);
    const auto until = Clock::now() + surroundings_.update_wait;

    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    for (;;) {
        PipeReply reply = AskGtg(request, surroundings_.pipe);
        // Closed, or closing while it was asked.
        const bool away = reply.status == Status::NotRunning || reply.status == Status::NoAnswer;
        if (!away || agent::Changes(request.operation) || !surroundings_.update_runs ||
            !surroundings_.update_runs() || Clock::now() >= until) {
            return reply;
        }
        (void)wake.wait_until(lock, context.stop, (std::min)(Clock::now() + kEvery, until),
                              [] { return false; });
        if (context.stop.stop_requested()) return reply;
    }
}

std::string Tools::WithVersions(std::string json, const std::string& gtg, const bool always) const {
    if (gtg.empty()) return json;
    {
        std::scoped_lock lock(told_->mutex);
        const bool told = std::exchange(told_->gtg, gtg) == gtg;
        if (told && !always) return json;
    }
    const std::string notice = VersionNotice(surroundings_.version, gtg);
    return notice.empty() ? json : agent::json::With(std::move(json), "versions", notice);
}

ToolResult Tools::Ask(const Request& request, const ToolContext& context) const {
    PipeReply reply = Reach(request, context);
    if (reply.status == Status::Answered &&
        (reply.result == Result::Ok || reply.result == Result::Refused)) {
        const std::string gtg = GtgRelease(reply.json);
        return {WithVersions(std::move(reply.json), gtg, false), reply.result == Result::Refused};
    }
    return Unanswered(request, reply);
}

ToolResult Tools::Status(const ToolContext& context) const {
    PipeReply reply = Reach({}, context);
    if (reply.status == Status::NotRunning) return Done(StatusWithoutGtg());
    if (reply.status == Status::Answered &&
        (reply.result == Result::Ok || reply.result == Result::Refused)) {
        const std::string gtg = GtgRelease(reply.json);
        return {WithVersions(std::move(reply.json), gtg, true), reply.result == Result::Refused};
    }
    return Unanswered({}, reply);
}

ToolResult Tools::Events(const ToolContext& context) const {
    Request request;
    request.operation = Operation::Events;
    PipeReply reply = Reach(request, context);
    const bool answered = reply.status == Status::Answered && reply.result == Result::Ok;
    if (!answered && reply.status != Status::NotRunning) {
        if (reply.status == Status::Answered && reply.result == Result::Refused) {
            const std::string gtg = GtgRelease(reply.json);
            return {WithVersions(std::move(reply.json), gtg, false), true};
        }
        return Unanswered(request, reply);
    }

    const auto now =
        std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
    std::string out;
    agent::json::Object root(out);
    root.Key("gtg") += answered ? reply.json : Unanswered(request, reply).json;
    root.Key("windows_system_log") +=
        DriverLogJson(ReadDriverLog(surroundings_.event_log, now.time_since_epoch().count()));
    root.Close();
    if (!answered) return Done(std::move(out));
    return Done(WithVersions(std::move(out), GtgRelease(reply.json), false));
}

namespace {

// Which of the reasons for there being no pipe it is.
Absence WhyAbsent(const Surroundings& surroundings) {
    if (surroundings.update_runs && surroundings.update_runs()) return {"updating", kUpdating};
    const std::optional<bool> runs = surroundings.gtg_runs ? surroundings.gtg_runs() : false;
    if (!runs) return {"cannot_tell", kCannotTell};
    if (!*runs) return {"not_running", kNotRunning};
    const settings::AgentPreference allowed = settings::LoadAgentPreference();
    if (allowed.read || allowed.tune || allowed.protect || allowed.release) {
        return {"not_answering", kNotAnswering};
    }
    return {"not_opened_to_agents", kNotOpened};
}

}  // namespace

std::string Tools::StatusWithoutGtg() const {
    const Absence absence = WhyAbsent(surroundings_);
    const bool closed = absence.word == "not_running";
    const settings::LoadResult saved = settings::Load();
    const OpenedCard opened = surroundings_.open_card();
    CardFacts facts;
    CardReading now;
    if (opened.card) {
        facts = opened.card->Facts();
        now = opened.card->Read();
    }

    std::string message(absence.message);
    if (closed && opened.card) message += " Nothing protects the card from overheating.";
    if (now.limit_mw) {
        message += std::format(" The card is at {:.0f} W", *Watts(now.limit_mw));
        message += saved.loaded ? std::format("; the saved working limit is {} W.",
                                              saved.config.normal_power_w)
                                : std::string("; no settings are saved.");
    } else if (!opened.problem.empty()) {
        message += " " + opened.problem;
    }

    std::string out;
    agent::json::Object root(out);
    root.Text("gtg", absence.word);
    // Whether a GTG that does not answer protects the card cannot be told.
    if (closed) {
        root.Bool("protected", false);
    } else {
        root.Null("protected");
    }
    root.Text("message", message);
    // These are GTG's to give: what follows is read from the card right now,
    // by this program.
    root.Null("captured_at");
    if (now.temperature_c) {
        root.Integer("temperature_c", *now.temperature_c);
    } else {
        root.Null("temperature_c");
    }
    root.Number("power_w", Watts(now.power_mw));
    root.Number("power_limit_w", Watts(now.limit_mw));
    root.Null("displayed_fps");
    root.Null("fps_kind");
    root.Null("fps_captured_at");
    if (saved.loaded) {
        agent::AppendSettings(root.Key("settings"), saved.config);
    } else {
        root.Null("settings");
    }
    if (opened.card) {
        agent::json::Object card(root.Key("card"));
        card.Text("name",
                  peer::wire::EncodeUtf8(
                      peer::CleanName(std::wstring(facts.name.begin(), facts.name.end())), 96));
        card.Number("minimum_w", Watts(facts.minimum_mw));
        card.Number("maximum_w", Watts(facts.maximum_mw));
        card.Number("default_w", Watts(facts.default_mw));
        card.Close();
    } else {
        root.Null("card");
    }
    root.Close();
    return out;
}

ToolResult Tools::Unanswered(const Request& request, const PipeReply& reply) const {
    // A change that had left may have been made: saying it was not would have
    // it made twice.
    const bool maybe_done = agent::Changes(request.operation) && reply.sent &&
                            (reply.status == Status::NoAnswer || reply.status == Status::Failed ||
                             reply.result == Result::TimedOut || reply.result == Result::Failed);
    if (maybe_done && reply.status != Status::WrongVersion) {
        return Not(
            "unknown_outcome",
            "GTG did not say whether this was done. Look at gtg_status before trying again.");
    }

    switch (reply.status) {
        case Status::NotRunning: {
            const Absence absence = WhyAbsent(surroundings_);
            std::string message(absence.message);
            if (absence.word == "updating") {
                message += agent::Changes(request.operation)
                               ? " Nothing was changed. Try again when gtg_status answers."
                               : " Try again in a moment.";
            }
            return Not(absence.word, message);
        }
        case Status::NotGtg:
            return Not("not_gtg",
                       "Another program answers under GTG's name, so nothing was asked of it. The "
                       "person should look at what is running.");
        case Status::NoAccess:
            return Not("no_access",
                       "GTG is running but does not take requests from here. Either this program "
                       "runs in a sandbox, with less than the person's own rights, or GTG runs "
                       "under another Windows account. Run gtg-mcp.exe as the person GTG runs for, "
                       "outside the sandbox.");
        case Status::Busy:
            return Not("busy", "GTG is answering others. Try again.");
        case Status::WrongVersion:
            return Not("wrong_version",
                       std::format("GTG speaks version {} of this interface and this tool speaks "
                                   "{}. Use the gtg-mcp.exe that came with the running GTG.",
                                   reply.version, agent::kVersion));
        case Status::NoAnswer:
            return Not("no_answer", "GTG did not answer in time. Try again.");
        case Status::Answered:
            if (reply.result == Result::TimedOut) {
                return Not("no_answer", "GTG did not get to it in time. Try again.");
            }
            if (reply.result == Result::Malformed) {
                return Not("invalid_argument",
                           "GTG does not take this request. It may be older than this tool.");
            }
            if (reply.result == Result::Unsupported) {
                return Not("gtg_too_old",
                           "The running GTG is older than this tool and does not know this "
                           "request. Use the gtg-mcp.exe in the folder of the running GTG, or "
                           "have the person update GTG.");
            }
            return Not("failed", "GTG could not make an answer.");
        case Status::Failed:
            break;
    }
    return Not("failed", std::format("GTG could not be asked (Win32 {}).", reply.error));
}

ToolResult Tools::Measure(const std::int64_t seconds, const ToolContext& context) const {
    using Clock = std::chrono::steady_clock;
    // Ten a second: the card's own figures change no faster, and a read is
    // well under a millisecond.
    constexpr auto kEvery = std::chrono::milliseconds(100);

    const OpenedCard opened = surroundings_.open_card();
    if (!opened.card) return Not("no_gpu", opened.problem);

    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    Measurement measurement(opened.card->Energy());
    const auto start = Clock::now();
    const auto end = start + std::chrono::seconds(seconds);
    auto next = start;
    std::int64_t told = 0;
    for (;;) {
        const auto now = Clock::now();
        const double elapsed = std::chrono::duration<double>(now - start).count();
        const CardReading reading = opened.card->Read();
        if (!reading.Answered()) {
            return Not("card_stopped_answering",
                       std::format("The card stopped answering after {:.1f} s. Its driver may have "
                                   "been reset; see gtg_events.",
                                   elapsed));
        }
        measurement.Add(elapsed, reading);
        if (now >= end) return Done(measurement.Json(opened.card->Energy()));

        if (const auto whole = static_cast<std::int64_t>(elapsed); whole > told) {
            told = whole;
            if (context.progress) context.progress(elapsed, static_cast<double>(seconds));
        }
        next = (std::max)(next + kEvery, now);
        (void)wake.wait_until(lock, context.stop, (std::min)(next, end), [] { return false; });
        if (context.stop.stop_requested()) return Not("cancelled", "The measurement was stopped.");
    }
}

std::optional<bool> GtgProcessRuns() {
    return ProgramRuns(kGtgProgramName);
}

}  // namespace gtg::mcp
