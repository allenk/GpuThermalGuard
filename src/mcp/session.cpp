#include "mcp/session.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <format>
#include <iterator>
#include <optional>
#include <utility>

#include "agent/json_out.hpp"

namespace gtg::mcp {
namespace {

using update::json::Quote;
using update::json::Value;

constexpr int kParseError = -32700;
constexpr int kInvalidRequest = -32600;
constexpr int kMethodNotFound = -32601;
constexpr int kInvalidParams = -32602;
constexpr int kUnsupportedProtocol = -32022;

constexpr std::string_view kMetaVersion = "io.modelcontextprotocol/protocolVersion";
constexpr std::string_view kMetaCapabilities = "io.modelcontextprotocol/clientCapabilities";
constexpr std::string_view kMetaServer = "io.modelcontextprotocol/serverInfo";

// 2025-03-26 is left out: it obliges a server to take several messages in one,
// which nothing before or after it does.
constexpr std::array<std::string_view, 3> kOldProtocols{"2024-11-05", "2025-06-18",
                                                        kNewestOldProtocol};

// A client asks for one thing at a time or a few; more is a client gone wrong.
constexpr std::size_t kMostCalls = 8;

// The tools never change while the program runs.
constexpr int kListsAreGoodForMs = 3'600'000;

constexpr std::string_view kInstructions =
    "GPU Thermal Guard (GTG) protects this machine's NVIDIA GPU: when the card gets too hot it "
    "lowers the power limit at once and holds it there. These tools read it and, as far as the "
    "person has allowed in GTG's window, change its power limit and settings. A refusal says which "
    "permission is missing; only the person can give it, so ask them. GTG checks that a setting is "
    "possible, not that it is wise. Begin with gtg_status. To find the best power limit for a job, "
    "use gtg_try and gtg_measure at a few limits, then gtg_apply with the one chosen. While the "
    "card is held at safe power, changing settings is refused and does not end the hold. An answer "
    "with `versions` means that GTG and these tools are of different releases; it says what to do.";

// Room for a client that describes itself at length; the machine's own user is
// at the other end.
constexpr update::json::Limits kLimits{kLongestLine, 32, 64 * 1024, 20'000};

std::string ServerInfo(const std::string_view version) {
    std::string out;
    agent::json::Object info(out);
    info.Text("name", "gtg-mcp");
    info.Text("title", "GPU Thermal Guard");
    info.Text("version", version);
    info.Close();
    return out;
}

// A request ID as it goes back: the very same string or integer.
std::optional<std::string> IdText(const Value* id) {
    if (id == nullptr) return std::nullopt;
    if (id->IsString()) return Quote(id->text);
    if (id->integer) return std::to_string(*id->integer);
    return std::nullopt;
}

const Value* Member(const Value* object, const std::string_view name) {
    return object != nullptr ? object->Find(name) : nullptr;
}

}  // namespace

struct Session::Incoming {
    std::string id;
    std::string method;
    const Value* params{};
    // Speaks the generation without a handshake.
    bool modern{};
};

Session::Session(const Tools& tools, std::string version,
                 std::function<void(std::string_view)> write)
    : tools_(tools), version_(std::move(version)), write_(std::move(write)) {}

Session::~Session() {
    std::list<Call> calls;
    {
        std::scoped_lock lock(mutex_);
        for (Call& call : calls_)
            call.thread.request_stop();
    }
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [this] {
        return std::all_of(calls_.begin(), calls_.end(), [](const Call& c) { return c.done; });
    });
    calls.swap(calls_);
}

void Session::Handle(const std::string_view line) {
    if (line.find_first_not_of(" \t\r") == std::string_view::npos) return;
    const auto parsed = update::json::Parse(line, kLimits);
    if (!parsed.value) {
        Fail({}, kParseError, "Parse error: " + parsed.error);
        return;
    }
    const Value& message = *parsed.value;
    const Value* version = message.Find("jsonrpc");
    const Value* method = message.Find("method");
    const Value* id = message.Find("id");
    const std::optional<std::string> id_text = IdText(id);
    if (!message.IsObject() || version == nullptr || version->text != "2.0") {
        Fail(id_text.value_or(""), kInvalidRequest, "Invalid request");
        return;
    }
    if (method == nullptr) {
        // An answer to something this server never asks.
        if (message.Find("result") != nullptr || message.Find("error") != nullptr) return;
        Fail(id_text.value_or(""), kInvalidRequest, "Invalid request: no method");
        return;
    }
    if (!method->IsString() || (id != nullptr && !id_text)) {
        Fail(id_text.value_or(""), kInvalidRequest, "Invalid request");
        return;
    }

    const Value* params = message.Find("params");
    if (id == nullptr) {
        // A notification is never answered, whatever is wrong with it.
        if (method->text == "notifications/cancelled") Cancel(params);
        return;
    }
    if (params != nullptr && !params->IsObject()) {
        Fail(*id_text, kInvalidParams, "Invalid params: not an object");
        return;
    }
    HandleRequest({*id_text, method->text, params, false});
}

void Session::HandleOverlong() {
    Fail({}, kInvalidRequest, std::format("Invalid request: over {} bytes", kLongestLine));
}

void Session::HandleRequest(const Incoming& request) {
    if (request.method == "initialize") {
        Initialize(request);
        return;
    }
    const Value* meta = Member(request.params, "_meta");
    const Value* spoken = Member(meta, kMetaVersion);
    if (spoken == nullptr) {
        // Not even a version: only a client that opened with `initialize`, or
        // one asking whether anybody is there, may leave it out.
        if (request.method == "ping") {
            Reply(request.id, "{}");
        } else if (!initialized_) {
            Fail(request.id, kInvalidParams,
                 std::format("Invalid params: _meta has no {}, and there was no initialize",
                             kMetaVersion));
        } else if (request.method == "tools/list") {
            ListTools(request);
        } else if (request.method == "tools/call") {
            CallTool(request);
        } else {
            Fail(request.id, kMethodNotFound, "Method not found");
        }
        return;
    }

    if (!spoken->IsString() || Member(meta, kMetaCapabilities) == nullptr ||
        !Member(meta, kMetaCapabilities)->IsObject()) {
        Fail(request.id, kInvalidParams,
             std::format("Invalid params: _meta needs {} and {}", kMetaVersion, kMetaCapabilities));
        return;
    }
    if (spoken->text != kModernProtocol) {
        Fail(request.id, kUnsupportedProtocol, "Unsupported protocol version",
             std::format("{{\"supported\":[{}],\"requested\":{}}}", Quote(kModernProtocol),
                         Quote(spoken->text)));
        return;
    }
    Incoming modern = request;
    modern.modern = true;
    if (request.method == "server/discover") {
        Discover(modern);
    } else if (request.method == "tools/list") {
        ListTools(modern);
    } else if (request.method == "tools/call") {
        CallTool(modern);
    } else {
        Fail(request.id, kMethodNotFound, "Method not found");
    }
}

void Session::Initialize(const Incoming& request) {
    const Value* wanted = Member(request.params, "protocolVersion");
    if (wanted == nullptr || !wanted->IsString()) {
        Fail(request.id, kInvalidParams, "Invalid params: no protocolVersion");
        return;
    }
    // The client's own version if it is one of these. Otherwise the nearest it
    // can be expected to know: versions are dates, so they compare as text.
    std::string_view answer = kNewestOldProtocol;
    if (std::find(kOldProtocols.begin(), kOldProtocols.end(), wanted->text) !=
        kOldProtocols.end()) {
        answer = wanted->text;
    } else if (wanted->text < kOldProtocols[1]) {
        answer = kOldProtocols[0];
    }
    initialized_ = true;

    std::string out;
    agent::json::Object result(out);
    result.Text("protocolVersion", answer);
    result.Key("capabilities") += "{\"tools\":{}}";
    result.Key("serverInfo") += ServerInfo(version_);
    result.Text("instructions", kInstructions);
    result.Close();
    Reply(request.id, out);
}

void Session::Discover(const Incoming& request) {
    std::string out;
    agent::json::Object result(out);
    result.Text("resultType", "complete");
    result.Key("supportedVersions") += "[" + Quote(kModernProtocol) + "]";
    result.Key("capabilities") += "{\"tools\":{}}";
    result.Text("instructions", kInstructions);
    result.Integer("ttlMs", kListsAreGoodForMs);
    result.Text("cacheScope", "public");
    {
        agent::json::Object meta(result.Key("_meta"));
        meta.Key(kMetaServer) += ServerInfo(version_);
        meta.Close();
    }
    result.Close();
    Reply(request.id, out);
}

void Session::ListTools(const Incoming& request) {
    std::string out;
    agent::json::Object result(out);
    if (request.modern) result.Text("resultType", "complete");
    result.Key("tools").push_back('[');
    for (const Tool& tool : Tools::All()) {
        if (&tool != Tools::All().data()) out.push_back(',');
        out += Tools::Definition(tool);
    }
    out.push_back(']');
    if (request.modern) {
        result.Integer("ttlMs", kListsAreGoodForMs);
        result.Text("cacheScope", "public");
    }
    result.Close();
    Reply(request.id, out);
}

void Session::CallTool(const Incoming& request) {
    const Value* name = Member(request.params, "name");
    if (name == nullptr || !name->IsString()) {
        Fail(request.id, kInvalidParams, "Invalid params: no tool name");
        return;
    }
    const Tool* tool = Tools::Find(name->text);
    if (tool == nullptr) {
        Fail(request.id, kInvalidParams, "Unknown tool: " + name->text);
        return;
    }
    const Value* given = Member(request.params, "arguments");
    std::optional<Value> arguments;
    if (given != nullptr) arguments = *given;
    const std::optional<std::string> token =
        IdText(Member(Member(request.params, "_meta"), "progressToken"));

    Reap();
    std::scoped_lock lock(mutex_);
    if (std::any_of(calls_.begin(), calls_.end(),
                    [&](const Call& call) { return call.id == request.id; })) {
        Fail(request.id, kInvalidRequest, "Invalid request: this id is still in use");
        return;
    }
    const auto result_text = [modern = request.modern](const ToolResult& result) {
        std::string out;
        agent::json::Object object(out);
        if (modern) object.Text("resultType", "complete");
        object.Key("content") += "[{\"type\":\"text\",\"text\":" + Quote(result.json) + "}]";
        object.Bool("isError", result.error);
        object.Close();
        return out;
    };
    if (calls_.size() >= kMostCalls) {
        Reply(request.id,
              result_text(
                  {agent::json::Refusal("busy", "Too many calls are running. Try again."), true}));
        return;
    }

    Call& call = calls_.emplace_back();
    call.id = request.id;
    try {
        call.thread = std::jthread([this, &call, tool, token, result_text,
                                    arguments = std::move(arguments)](const std::stop_token stop) {
            ToolContext context;
            context.stop = stop;
            if (token) {
                context.progress = [&](const double done, const double total) {
                    if (stop.stop_requested()) return;
                    Write(
                        std::format("{{\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\","
                                    "\"params\":{{\"progressToken\":{},\"progress\":{:.1f},"
                                    "\"total\":{:.1f}}}}}",
                                    *token, done, total));
                };
            }
            ToolResult result;
            try {
                result = tools_.Call(*tool, arguments ? &*arguments : nullptr, context);
            } catch (const std::exception&) {
                result = {
                    agent::json::Refusal("failed", "This tool ran into a problem of its own."),
                    true};
            }
            // Nobody waits for the answer to a request that was called off.
            if (!stop.stop_requested()) Reply(call.id, result_text(result));

            std::scoped_lock done(mutex_);
            call.done = true;
            idle_.notify_all();
        });
    } catch (const std::exception&) {
        calls_.pop_back();
        Reply(request.id,
              result_text({agent::json::Refusal("failed", "No thread could be started."), true}));
    }
}

void Session::Cancel(const Value* params) {
    const std::optional<std::string> id = IdText(Member(params, "requestId"));
    if (!id) return;
    std::scoped_lock lock(mutex_);
    for (Call& call : calls_) {
        if (call.id == *id) call.thread.request_stop();
    }
}

bool Session::Finish(const std::chrono::milliseconds longest) {
    std::unique_lock lock(mutex_);
    for (Call& call : calls_)
        call.thread.request_stop();
    return idle_.wait_for(lock, longest, [this] {
        return std::all_of(calls_.begin(), calls_.end(), [](const Call& c) { return c.done; });
    });
}

// Joins the threads that have ended. Their last act is to say so under the
// lock, so the wait is for the few instructions after it.
void Session::Reap() {
    std::list<Call> ended;
    std::scoped_lock lock(mutex_);
    for (auto call = calls_.begin(); call != calls_.end();) {
        const auto next = std::next(call);
        if (call->done) ended.splice(ended.end(), calls_, call);
        call = next;
    }
}

void Session::Reply(const std::string_view id, const std::string_view result) {
    Write(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", id, result));
}

// Without an ID when the request's could not be read.
void Session::Fail(const std::string_view id, const int code, const std::string_view message,
                   const std::string_view data) {
    std::string out = "{\"jsonrpc\":\"2.0\",";
    if (!id.empty()) out += std::format("\"id\":{},", id);
    out += std::format("\"error\":{{\"code\":{},\"message\":{}", code, Quote(message));
    if (!data.empty()) out += std::format(",\"data\":{}", data);
    out += "}}";
    Write(out);
}

void Session::Write(const std::string& message) {
    std::scoped_lock lock(writing_);
    write_(message);
}

}  // namespace gtg::mcp
