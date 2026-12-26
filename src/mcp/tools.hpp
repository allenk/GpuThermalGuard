#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>

#include "drvevent/watcher.hpp"
#include "mcp/card.hpp"
#include "mcp/pipe_client.hpp"
#include "update/json.hpp"

// The tools an agent is offered: their names, their arguments and what each
// one does. The words sent to a client and the check of what comes back are
// made from the same table, so they cannot disagree.
namespace gtg::mcp {

struct Argument {
    enum class Kind { Integer, Boolean };

    std::string_view name;
    std::string_view description;
    Kind kind{Kind::Integer};
    std::int64_t lowest{};
    std::int64_t highest{};
    bool required{};
};

struct Tool {
    std::string_view name;
    std::string_view title;
    std::string_view description;
    std::span<const Argument> arguments;
    // For the client, which may ask the person first.
    bool changes{};
    bool destructive{};
};

struct ToolResult {
    std::string json;
    // The tool did not do what was asked; `json` says why.
    bool error{};
};

struct ToolContext {
    std::stop_token stop;
    // How far a long one is, in seconds. May be empty.
    std::function<void(double done, double total)> progress;
};

// What the tools work with, so a test can stand in for all of it.
struct Surroundings {
    PipeOptions pipe;
    std::function<OpenedCard()> open_card{OpenNvidiaCard};
    // Whether a GTG runs here, going by the name of its program; nothing when
    // this program is not shown what runs.
    std::function<std::optional<bool>()> gtg_runs;
    const drvevent::WevtApi* event_log{};
    // This program's release.
    std::string version;
    // Whether GTG is being updated, which closes it for a few seconds.
    std::function<bool()> update_runs;
    // How long reading waits for it to come back from that.
    std::chrono::milliseconds update_wait{15'000};
};

class Tools {
public:
    explicit Tools(Surroundings surroundings) : surroundings_(std::move(surroundings)) {}

    [[nodiscard]] static std::span<const Tool> All();
    [[nodiscard]] static const Tool* Find(std::string_view name);
    // The tool's definition as a client reads it.
    [[nodiscard]] static std::string Definition(const Tool& tool);

    // `arguments` may be null, for none. May be called from several threads.
    [[nodiscard]] ToolResult Call(const Tool& tool, const update::json::Value* arguments,
                                  const ToolContext& context) const;

private:
    [[nodiscard]] ToolResult Ask(const agent::Request& request, const ToolContext& context) const;
    [[nodiscard]] ToolResult Status(const ToolContext& context) const;
    [[nodiscard]] ToolResult Events(const ToolContext& context) const;
    [[nodiscard]] ToolResult Measure(std::int64_t seconds, const ToolContext& context) const;
    // GTG's answer. Reading waits out the restart of an update; a change is
    // sent once, whatever comes of it.
    [[nodiscard]] PipeReply Reach(const agent::Request& request, const ToolContext& context) const;
    // `json` with a word about the two releases, if they differ: `always`, or
    // only when it has not been said of this GTG yet.
    [[nodiscard]] std::string WithVersions(std::string json, const std::string& gtg,
                                           bool always) const;
    // Without GTG's answer: what this program can see by itself.
    [[nodiscard]] std::string StatusWithoutGtg() const;
    [[nodiscard]] ToolResult Unanswered(const agent::Request& request,
                                        const PipeReply& reply) const;

    // The last release of GTG that answered; the client knows about it.
    struct Told {
        std::mutex mutex;
        std::string gtg;
    };

    Surroundings surroundings_;
    std::shared_ptr<Told> told_{std::make_shared<Told>()};
};

[[nodiscard]] std::optional<bool> GtgProcessRuns();

}  // namespace gtg::mcp
