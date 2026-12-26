// Tests of the cmdkeeper feature (GTG_FEATURE_CKP): the status reader, the
// pipe client and its thread, and the grouping of processes by job.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ckp/status.hpp"
#include "ckp/watcher.hpp"
#include "peer/crypto.hpp"
#include "peer/keys.hpp"
#include "peer/protocol.hpp"
#include "topapp/jobs.hpp"
#include "topapp/leader.hpp"
#include "topapp/sampler.hpp"
#include "tray/osd_details.hpp"
#include "tray/osd_host_view.hpp"

namespace {

void Require(const bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

// --- The status answer ----------------------------------------------------

struct JobText {
    std::string id;
    std::string title;
    std::string kind{"foreground"};
    std::string host{"windows"};
    std::string state{"ready"};
    std::string pid{"0"};
    std::string extra;
};

// A JobView in cmdkeeper's shape: the fields GTG reads and the ones it skips.
std::string JobJson(const JobText& job) {
    return "{\"adhoc\":false,\"cols\":120,\"detail\":\"\",\"exit_code\":null,\"folder\":\"\","
           "\"groups\":[\"daemon\",\"models\"],\"host\":\"" +
           job.host + "\",\"id\":\"" + job.id + "\",\"kind\":\"" + job.kind +
           "\",\"marker\":0,\"origin\":\"registry\",\"output_end\":12345,\"pid\":" + job.pid +
           ",\"ready\":true,\"requested_by\":\"\",\"rows\":30,\"run_id\":7,"
           "\"started_ms\":1797610065842,\"state\":\"" +
           job.state + "\",\"takeover\":false,\"title\":\"" + job.title +
           "\",\"view\":\"\",\"viewer_pid\":null,\"window\":false" + job.extra + "}";
}

std::string Answer(const std::string& jobs, const std::string& data_extra = {}) {
    return "{\"ok\":true,\"data\":{\"boot_key\":\"b\",\"build\":\"0.2.10\",\"daemon_pid\":4321,"
           "\"folders\":[\"daemon\"],\"generation\":3,\"jobs\":[" +
           jobs + "],\"markers\":true,\"registry_path\":\"C:\\\\x\\\\registry.toml\"," +
           "\"registry_problems\":[],\"restore\":null" + data_extra + "}}";
}

void TestCkpStatusReadsTheSchema() {
    using gtg::ckp::JobKind;
    using gtg::ckp::JobState;
    // The title carries a direction override twice -- escaped, and as raw
    // UTF-8 -- and both are dropped. The escape is spelled in two pieces so
    // the source holds no escape sequence of its own.
    const std::string override_escaped = std::string("\\") + "u202e";
    const std::string jobs =
        JobJson({"model", "Qwen FP8 (vllm.cpp)", "controller", "windows", "ready", "34044"}) + "," +
        JobJson({"sync", "Vault " + override_escaped + "sync\xE2\x80\xAE", "foreground", "windows",
                 "running", "28164"}) +
        "," + JobJson({"idle-one", "Idle", "foreground", "windows", "idle", "0"}) + "," +
        JobJson({"wsl-job", "", "foreground", "wsl", "detected", "null"}) + "," +
        JobJson({"newer", "  ", "service", "windows", "paused", "12"});
    const auto parsed = gtg::ckp::ParseStatus(Answer(jobs));
    Require(parsed.status.has_value(), "a status in cmdkeeper's shape is read: " + parsed.error);
    const auto& all = parsed.status->jobs;
    Require(all.size() == 5, "every job is read, live or not");
    Require(all[0].id == L"model" && all[0].title == L"Qwen FP8 (vllm.cpp)" &&
                all[0].kind == JobKind::Controller && all[0].state == JobState::Ready &&
                all[0].pid == 34044u && !all[0].wsl && all[0].started_ms == 1797610065842LL,
            "a controller's fields");
    Require(all[1].title == L"Vault sync" && all[1].state == JobState::Running,
            "direction overrides are dropped, escaped or not");
    Require(all[2].state == JobState::NotLive && !all[2].pid, "idle is not live; pid 0 is none");
    Require(all[3].wsl && all[3].title == L"wsl-job" && !all[3].pid,
            "an empty title is the id; a null pid is none");
    Require(all[4].state == JobState::NotLive && all[4].kind == JobKind::Other &&
                all[4].title == L"newer",
            "an unknown state is not live and an unknown kind is other -- neither refuses");
    const auto live = gtg::ckp::LiveJobs(*parsed.status);
    Require(live.size() == 3 && live[0].id == L"model" && live[1].id == L"sync" &&
                live[2].id == L"wsl-job",
            "the live jobs, in cmdkeeper's order");

    // Whitespace JSON allows, and fields GTG skips however they are built.
    const std::string spaced =
        " \r\n{ \"data\" : {\"jobs\" : [ ] , \"x\" : [1, -2.5e+3, "
        "{\"a\":[[[[[[[[[[0]]]]]]]]]]}, true, false, null, \"s\"]} ,"
        "\t\"ok\" : true , \"z\": {} }\r\n";
    const auto roomy = gtg::ckp::ParseStatus(spaced);
    Require(roomy.status.has_value() && roomy.status->jobs.empty(),
            "whitespace and skipped fields of any shape are accepted: " + roomy.error);
}

void TestCkpStatusRefusals() {
    const std::string lone_high = std::string("\\") + "ud800";
    const std::string lone_low = std::string("\\") + "udc00";
    const std::string good = Answer(JobJson({"a", "A", "foreground", "windows", "ready", "1"}));
    Require(gtg::ckp::ParseStatus(good).status.has_value(), "the base answer is good");
    const auto job_with = [&](const std::string& extra) {
        return Answer(JobJson({"a", "A", "foreground", "windows", "ready", "1", extra}));
    };
    const auto job_field = [&](const std::string& field, const std::string& value) {
        std::string text =
            Answer("{\"id\":\"a\",\"state\":\"ready\",\"" + field + "\":" + value + "}");
        return text;
    };
    std::string deep = "0";
    for (int i = 0; i < 17; ++i)
        deep = "[" + deep + "]";
    std::string many_jobs;
    for (int i = 0; i < 257; ++i) {
        if (i != 0) many_jobs += ",";
        many_jobs += "{\"id\":\"j" + std::to_string(i) + "\",\"state\":\"idle\"}";
    }
    std::string padding;
    for (int i = 0; i < 30'000; ++i)
        padding += "\"xxxxxxx\",";
    padding += "0";

    const std::vector<std::pair<std::string, std::string>> refused{
        {"", "an empty line"},
        {"{", "an unfinished object"},
        {good.substr(0, good.size() - 1), "a truncated answer"},
        {good + " x", "data after the answer"},
        {good + good, "two answers"},
        {"[]", "an array"},
        {"{\"ok\":false,\"error\":\"no\"}", "an answer that is not ok"},
        {"{\"ok\":true}", "no data"},
        {"{\"ok\":true,\"data\":{}}", "no jobs"},
        {"{\"ok\":true,\"data\":{\"jobs\":{}}}", "jobs not an array"},
        {"{\"ok\":true,\"data\":{\"jobs\":[1]}}", "a job not an object"},
        {"{\"ok\":true,\"data\":{\"jobs\":[{\"id\":\"a\",\"state\":\"ready\"},]}}",
         "a trailing comma"},
        {"{\"ok\":true,\"data\":{\"jobs\":[{\"state\":\"ready\"}]}}", "a job without an id"},
        {"{\"ok\":true,\"data\":{\"jobs\":[{\"id\":\"a\"}]}}", "a job without a state"},
        {"{\"ok\":true,\"data\":{\"jobs\":[{\"id\":\" \",\"state\":\"ready\"}]}}", "an empty id"},
        {job_field("pid", "\"12\""), "a pid that is a string"},
        {job_field("pid", "-1"), "a negative pid"},
        {job_field("pid", "4294967296"), "a pid past 32 bits"},
        {job_field("pid", "1.5"), "a fractional pid"},
        {job_field("pid", "1e3"), "a pid with an exponent"},
        {job_field("pid", "01"), "a leading zero"},
        {job_field("started_ms", "99999999999999999999"), "a time past 63 bits"},
        {job_field("window", "1"), "a window that is not a boolean"},
        {job_field("title", "7"), "a title that is a number"},
        {Answer("{\"id\":\"a\",\"state\":5}"), "a state that is a number"},
        {Answer("{\"id\":\"a\",\"state\":\"ready\",\"state\":\"idle\"}"), "a repeated key"},
        {"{\"ok\":true,\"ok\":true,\"data\":{\"jobs\":[]}}", "a repeated ok"},
        {"{\"ok\":true,\"data\":{\"jobs\":[]},\"data\":{\"jobs\":[]}}", "a repeated data"},
        {"{\"ok\":true,\"data\":{\"jobs\":[],\"jobs\":[]}}", "repeated jobs"},
        {job_field("title", "\"a\x01z\""), "a raw control character"},
        {job_field("title", "\"\xC0\x80\""), "an overlong UTF-8 form"},
        {job_field("title", "\"\xED\xA0\x80\""), "a UTF-8 surrogate"},
        {job_field("title", "\"\xF4\x90\x80\x80\""), "past U+10FFFF"},
        {job_field("title", "\"\xE2\x80\""), "a cut UTF-8 sequence"},
        {job_field("title", "\"" + lone_high + "\""), "a lone high surrogate escape"},
        {job_field("title", "\"" + lone_low + "\""), "a lone low surrogate escape"},
        {job_field("title", "\"\\x41\""), "an escape JSON does not have"},
        {job_with(",\"deep\":" + deep), "nesting past the bound"},
        {job_with(",\"long\":\"" + std::string(65 * 1024, 'x') + "\""), "a string past the bound"},
        {"{\"ok\":true,\"data\":{\"jobs\":[" + many_jobs + "]}}", "more than 256 jobs"},
        {Answer("", ",\"pad\":[" + padding + "]"), "an answer past 256 KiB"},
        {"{\"ok\":true,\"data\":{\"jobs\":[]}} // comment", "a comment"},
        {"\xEF\xBB\xBF{\"ok\":true,\"data\":{\"jobs\":[]}}", "a byte order mark"},
        {"{'ok':true}", "single quotes"},
        {"{\"ok\":True,\"data\":{\"jobs\":[]}}", "a literal JSON does not have"},
    };
    for (const auto& [text, what] : refused) {
        const auto parsed = gtg::ckp::ParseStatus(text);
        Require(!parsed.status.has_value() && !parsed.error.empty(), "refused: " + what);
    }
    // At the bound itself, not past it.
    std::string fits = std::string(16 * 1024, 'y');
    Require(gtg::ckp::ParseStatus(job_with(",\"long\":\"" + fits + "\"")).status.has_value(),
            "a long skipped string under the bound is fine");
    std::string sixteen = "0";
    for (int i = 0; i < 10; ++i)
        sixteen = "[" + sixteen + "]";
    Require(gtg::ckp::ParseStatus(job_with(",\"deep\":" + sixteen)).status.has_value(),
            "nesting under the bound is fine");
}

void TestCkpPipeName() {
    using gtg::ckp::PipeNameFor;
    Require(PipeNameFor(L"kwyshell") == L"\\\\.\\pipe\\cmdkeeper-kwyshell", "a plain name");
    Require(PipeNameFor(L"Allen Kuo") == L"\\\\.\\pipe\\cmdkeeper-allen-kuo",
            "letters lowered, a space a hyphen");
    Require(PipeNameFor(L"\x5F35\x4E09") == L"\\\\.\\pipe\\cmdkeeper---",
            "each non-ASCII character a hyphen");
    Require(PipeNameFor(L"a\xD83D\xDE00z") == L"\\\\.\\pipe\\cmdkeeper-a-z",
            "a surrogate pair is one character");
}

// --- The pipe client --------------------------------------------------------

// A pipe server inside the test, answering as cmdkeeper does: one request
// line, one answer line, per connection.
class TestPipeServer {
public:
    enum class Mode { Answer, Silent, Oversize, NoNewline };

    TestPipeServer(std::wstring name, const Mode mode, std::string answer,
                   const int connections = 1)
        : name_(std::move(name)),
          mode_(mode),
          answer_(std::move(answer)),
          connections_(connections) {
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        release_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        thread_ = std::thread([this] { Serve(); });
        (void)WaitForSingleObject(ready_, 5'000);
    }

    ~TestPipeServer() {
        stopping_ = true;
        SetEvent(release_);
        // A server waiting for a client gets one, and sees it is stopping.
        for (int i = 0; i < 50 && !done_; ++i) {
            const HANDLE poke = CreateFileW(name_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                            OPEN_EXISTING, 0, nullptr);
            if (poke != INVALID_HANDLE_VALUE) CloseHandle(poke);
            Sleep(20);
        }
        thread_.join();
        CloseHandle(ready_);
        CloseHandle(release_);
    }

    TestPipeServer(const TestPipeServer&) = delete;
    TestPipeServer& operator=(const TestPipeServer&) = delete;

    std::string Request() const {
        std::lock_guard lock(mutex_);
        return request_;
    }

    std::optional<SECURITY_IMPERSONATION_LEVEL> Level() const {
        std::lock_guard lock(mutex_);
        return level_;
    }

    int Served() const { return served_.load(); }

private:
    void Serve() {
        for (int n = 0; n < connections_ && !stopping_; ++n) {
            const HANDLE pipe = CreateNamedPipeW(
                name_.c_str(), PIPE_ACCESS_DUPLEX,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                PIPE_UNLIMITED_INSTANCES, 64 * 1024, 64 * 1024, 0, nullptr);
            SetEvent(ready_);
            if (pipe == INVALID_HANDLE_VALUE) break;
            const BOOL connected =
                ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
            if (!connected || stopping_) {
                CloseHandle(pipe);
                break;
            }
            std::string line;
            char c = 0;
            DWORD got = 0;
            while (line.size() < 4096 && ReadFile(pipe, &c, 1, &got, nullptr) && got == 1 &&
                   c != '\n') {
                line.push_back(c);
            }
            std::optional<SECURITY_IMPERSONATION_LEVEL> level;
            if (ImpersonateNamedPipeClient(pipe)) {
                HANDLE token = nullptr;
                if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
                    SECURITY_IMPERSONATION_LEVEL read{};
                    DWORD size = 0;
                    if (GetTokenInformation(token, TokenImpersonationLevel, &read, sizeof(read),
                                            &size)) {
                        level = read;
                    }
                    CloseHandle(token);
                }
                (void)RevertToSelf();
            }
            {
                std::lock_guard lock(mutex_);
                request_ = line;
                level_ = level;
            }
            DWORD written = 0;
            switch (mode_) {
                case Mode::Answer: {
                    const std::string text = answer_ + "\n";
                    (void)WriteFile(pipe, text.data(), static_cast<DWORD>(text.size()), &written,
                                    nullptr);
                    (void)FlushFileBuffers(pipe);
                    break;
                }
                case Mode::NoNewline:
                    (void)WriteFile(pipe, answer_.data(), static_cast<DWORD>(answer_.size()),
                                    &written, nullptr);
                    (void)FlushFileBuffers(pipe);
                    break;
                case Mode::Oversize: {
                    const std::string chunk(16 * 1024, 'x');
                    for (int i = 0; i < 40 && !stopping_; ++i) {
                        if (!WriteFile(pipe, chunk.data(), static_cast<DWORD>(chunk.size()),
                                       &written, nullptr)) {
                            break;
                        }
                    }
                    break;
                }
                case Mode::Silent:
                    (void)WaitForSingleObject(release_, 10'000);
                    break;
            }
            ++served_;
            (void)DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
        }
        done_ = true;
        SetEvent(ready_);
    }

    std::wstring name_;
    Mode mode_;
    std::string answer_;
    int connections_;
    HANDLE ready_{};
    HANDLE release_{};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> done_{false};
    std::atomic<int> served_{0};
    mutable std::mutex mutex_;
    std::string request_;
    std::optional<SECURITY_IMPERSONATION_LEVEL> level_;
    std::thread thread_;
};

std::wstring TestPipeName(const wchar_t* what) {
    static std::atomic<int> serial{0};
    return L"\\\\.\\pipe\\gtg-test-ckp-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
           std::to_wstring(++serial) + L"-" + what;
}

std::uint64_t ElapsedMs(const std::chrono::steady_clock::time_point since) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - since)
                                          .count());
}

void TestCkpPipeClient() {
    using gtg::ckp::Options;
    using gtg::ckp::ReadOutcome;
    using gtg::ckp::ReadStatusOnce;
    const std::string answer =
        Answer(JobJson({"model", "Model", "controller", "windows", "ready", "34044"}));

    // An answer, with the server's token for the client checked: it can
    // identify GTG and nothing more.
    {
        const std::wstring name = TestPipeName(L"answer");
        TestPipeServer server(name, TestPipeServer::Mode::Answer, answer);
        Options options;
        options.pipe = name;
        options.server_image.clear();
        const auto read = ReadStatusOnce(options, nullptr);
        Require(read.outcome == ReadOutcome::Ok && read.status && read.status->jobs.size() == 1 &&
                    read.status->jobs[0].pid == 34044u,
                "an answer is read: " + read.reason);
        const std::string request = server.Request();
        Require(request.find("\"op\":\"status\"") != std::string::npos &&
                    request.find("\"client\":\"gtg\"") != std::string::npos &&
                    request.find(std::to_string(GetCurrentProcessId())) != std::string::npos,
                "the request is the status request, saying who asks: " + request);
        const auto level = server.Level();
        Require(level.has_value() && *level == SecurityIdentification,
                "the server can identify the client and cannot act as it");
    }
    // The server's image is checked: the test's own server is not cmdkeeper.
    {
        const std::wstring name = TestPipeName(L"image");
        TestPipeServer server(name, TestPipeServer::Mode::Answer, answer);
        Options options;
        options.pipe = name;
        const auto refused = ReadStatusOnce(options, nullptr);
        Require(refused.outcome == ReadOutcome::Refused, "a server that is not cmdkeeper.exe");
    }
    {
        const std::wstring name = TestPipeName(L"own-image");
        TestPipeServer server(name, TestPipeServer::Mode::Answer, answer);
        Options options;
        options.pipe = name;
        options.server_image = L"GTG_TESTS.EXE";
        Require(ReadStatusOnce(options, nullptr).outcome == ReadOutcome::Ok,
                "the image check passes the image it names, whatever its case");
    }
    // No such pipe.
    {
        Options options;
        options.pipe = TestPipeName(L"absent");
        Require(ReadStatusOnce(options, nullptr).outcome == ReadOutcome::Absent,
                "no pipe is cmdkeeper absent");
    }
    // A server that never answers: the deadline ends the read.
    {
        const std::wstring name = TestPipeName(L"silent");
        TestPipeServer server(name, TestPipeServer::Mode::Silent, answer);
        Options options;
        options.pipe = name;
        options.server_image.clear();
        options.deadline_ms = 300;
        const auto started = std::chrono::steady_clock::now();
        const auto read = ReadStatusOnce(options, nullptr);
        const auto took = ElapsedMs(started);
        Require(read.outcome == ReadOutcome::Failed && took >= 250 && took < 2'000,
                "a silent server costs the deadline and no more: " + std::to_string(took) + " ms");
    }
    // ... and the stop event ends it sooner.
    {
        const std::wstring name = TestPipeName(L"stopped");
        TestPipeServer server(name, TestPipeServer::Mode::Silent, answer);
        Options options;
        options.pipe = name;
        options.server_image.clear();
        options.deadline_ms = 10'000;
        const HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread stopper([stop] {
            Sleep(150);
            SetEvent(stop);
        });
        const auto started = std::chrono::steady_clock::now();
        const auto read = ReadStatusOnce(options, stop);
        const auto took = ElapsedMs(started);
        stopper.join();
        CloseHandle(stop);
        Require(read.outcome == ReadOutcome::Stopped && took < 2'000,
                "the stop event ends a read at once: " + std::to_string(took) + " ms");
    }
    // An answer past the bound is refused without reading it all.
    {
        const std::wstring name = TestPipeName(L"oversize");
        TestPipeServer server(name, TestPipeServer::Mode::Oversize, answer);
        Options options;
        options.pipe = name;
        options.server_image.clear();
        const auto read = ReadStatusOnce(options, nullptr);
        Require(read.outcome == ReadOutcome::Malformed && read.reason == "answer too large",
                "an answer past 256 KiB is refused: " + read.reason);
    }
    // A line not ended is not an answer.
    {
        const std::wstring name = TestPipeName(L"no-newline");
        TestPipeServer server(name, TestPipeServer::Mode::NoNewline, answer);
        Options options;
        options.pipe = name;
        options.server_image.clear();
        Require(ReadStatusOnce(options, nullptr).outcome == ReadOutcome::Malformed,
                "an answer without its end of line is refused");
    }
    // Nonsense, ended properly, is refused too.
    {
        const std::wstring name = TestPipeName(L"nonsense");
        TestPipeServer server(name, TestPipeServer::Mode::Answer, "{\"ok\":true,\"data\":1}");
        Options options;
        options.pipe = name;
        options.server_image.clear();
        Require(ReadStatusOnce(options, nullptr).outcome == ReadOutcome::Malformed,
                "an answer that is not a status is refused");
    }
}

void TestCkpWatcherThread() {
    using gtg::ckp::Options;
    using gtg::ckp::Reading;
    using gtg::ckp::Watcher;
    const auto wait_for = [](const Watcher& watcher, const auto& ready, const int timeout_ms) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < until) {
            if (const auto reading = watcher.TryRead(); reading && ready(*reading)) return true;
            Sleep(20);
        }
        return false;
    };
    const std::string answer =
        Answer(JobJson({"model", "Model", "controller", "windows", "ready", "34044"}) + "," +
               JobJson({"old", "Old", "foreground", "windows", "idle", "0"}));
    {
        const std::wstring name = TestPipeName(L"watcher");
        TestPipeServer server(name, TestPipeServer::Mode::Answer, answer, 1'000);
        Watcher watcher;
        Options options;
        options.pipe = name;
        options.server_image.clear();
        options.interval_ms = 100;
        Require(watcher.Start(options) && watcher.Running(), "the watcher starts");
        Require(wait_for(
                    watcher,
                    [](const Reading& r) {
                        return r.present && r.jobs.size() == 1 && r.jobs[0].id == L"model" &&
                               r.read_unix_ms > 0;
                    },
                    3'000),
                "the watcher publishes the live jobs");
        Require(wait_for(
                    watcher, [&](const Reading&) { return server.Served() >= 3; }, 3'000),
                "it reads again at its interval");
        const auto started = std::chrono::steady_clock::now();
        watcher.Stop();
        Require(!watcher.Running() && ElapsedMs(started) < 1'000, "Stop returns at once");
        const auto after = watcher.TryRead();
        Require(after && !after->present && after->jobs.empty(), "a stopped watcher shows nothing");
    }
    {
        Watcher watcher;
        Options options;
        options.pipe = TestPipeName(L"watcher-absent");
        options.interval_ms = 100;
        Require(watcher.Start(options), "the watcher starts without cmdkeeper");
        Sleep(300);
        const auto reading = watcher.TryRead();
        Require(reading && !reading->present && reading->jobs.empty(), "no cmdkeeper, nothing");
        watcher.Stop();
    }
    // Stop during a read the server never answers.
    {
        const std::wstring name = TestPipeName(L"watcher-silent");
        TestPipeServer server(name, TestPipeServer::Mode::Silent, answer);
        Watcher watcher;
        Options options;
        options.pipe = name;
        options.server_image.clear();
        options.deadline_ms = 10'000;
        Require(watcher.Start(options), "the watcher starts");
        Sleep(200);
        const auto started = std::chrono::steady_clock::now();
        watcher.Stop();
        Require(ElapsedMs(started) < 1'000, "Stop does not wait for a read's deadline");
    }
}

// --- Jobs as groups of processes ------------------------------------------

using gtg::topapp::Column;
using gtg::topapp::JobMap;
using gtg::topapp::JobRoot;
using gtg::topapp::JobRoots;
using gtg::topapp::ProcessFigures;
using gtg::topapp::ProcessNode;

struct Tree {
    std::unordered_map<std::uint32_t, ProcessNode> nodes;

    std::optional<ProcessNode> operator()(const std::uint32_t pid) const {
        const auto found = nodes.find(pid);
        if (found == nodes.end()) return std::nullopt;
        return found->second;
    }
};

void TestCkpJobAttribution() {
    // 100 controller root (server); 101 its child.
    // 200 foreground root; 201 child; 202 grandchild; 203 great-grandchild.
    // 300 a process whose parent id 200 was reused: it is older than 200.
    // 400 a window job's root; 401 its child.
    Tree tree;
    tree.nodes = {
        {100, {1'000, 4}},   {101, {1'100, 100}}, {200, {2'000, 4}},   {201, {2'100, 200}},
        {202, {2'200, 201}}, {203, {2'300, 202}}, {300, {1'500, 200}}, {400, {4'000, 4}},
        {401, {4'100, 400}}, {500, {5'000, 4}},
    };
    const JobRoots roots{
        {L"server", 100, false, false},
        {L"shell", 200, true, false},
        {L"window", 400, false, false},
        {L"gone", 500, true, false},
    };
    // The last root was pinned to another process: gone.
    const std::vector<std::optional<std::uint64_t>> pinned{1'000, 2'000, 4'000, std::nullopt};
    JobMap map(roots, pinned);
    const auto of = [&](const std::uint32_t pid) {
        return map.Of(pid, false, tree);
    };
    Require(of(100) == 0u, "a controller is its root");
    Require(!of(101), "a controller's child is not the job");
    Require(of(200) == 1u && of(201) == 1u && of(202) == 1u && of(203) == 1u,
            "a foreground job is its root and every descendant");
    Require(!of(300), "a parent younger than its child is a reused pid, not adopted");
    Require(of(400) == 2u && !of(401), "a window job is its root alone");
    Require(!of(500) && !map.Knowable(3), "a root that is gone has no processes");
    Require(!of(999), "a process that cannot be read is nobody's");

    // A root pinned to an earlier process with the same pid: not the job.
    const std::vector<std::optional<std::uint64_t>> stale{999, 2'000, 4'000, std::nullopt};
    JobMap old(roots, stale);
    Require(!old.Of(100, false, tree), "a root pinned to another creation time is not the job");

    // WSL: one live WSL job takes GTG's WSL row; two take none.
    const JobRoots one_wsl{{L"shell", 200, true, false}, {L"linux", 0, true, true}};
    const std::vector<std::optional<std::uint64_t>> pins_one{2'000, std::nullopt};
    JobMap with_one(one_wsl, pins_one);
    Require(with_one.Of(77, true, tree) == 1u && with_one.Knowable(1),
            "the only WSL job is WSL's processes");
    const JobRoots two_wsl{{L"a", 0, true, true}, {L"b", 0, true, true}};
    const std::vector<std::optional<std::uint64_t>> pins_two{std::nullopt, std::nullopt};
    JobMap with_two(two_wsl, pins_two);
    Require(!with_two.Of(77, true, tree) && !with_two.Knowable(0) && !with_two.Knowable(1),
            "two WSL jobs: WSL is neither's");

    // A chain longer than the bound ends the walk.
    Tree chain;
    for (std::uint32_t pid = 1'000; pid < 1'100; ++pid)
        chain.nodes[pid] = {pid, pid == 1'000 ? 0u : pid - 1};
    const JobRoots deep{{L"top", 1'000, true, false}};
    const std::vector<std::optional<std::uint64_t>> pin_deep{1'000};
    JobMap deep_map(deep, pin_deep);
    Require(deep_map.Of(1'050, false, chain) == 0u, "a descendant within the bound is found");
    Require(!deep_map.Of(1'099, false, chain), "the walk up is bounded");
}

ProcessFigures Figures(const std::wstring& app, const double cpu, const double ram_private,
                       const std::uint64_t shareable, const bool wsl = false) {
    ProcessFigures held;
    held.app = app;
    held.wsl = wsl;
    held.values[static_cast<std::size_t>(Column::Cpu)] = cpu;
    held.values[static_cast<std::size_t>(Column::Ram)] = ram_private;
    held.shareable = shareable;
    return held;
}

void TestCkpJobTotals() {
    using gtg::topapp::Bit;
    Tree tree;
    tree.nodes = {{200, {2'000, 4}},
                  {201, {2'100, 200}},
                  {202, {2'200, 201}},
                  {300, {3'000, 4}},
                  {301, {3'100, 4}}};
    const JobRoots roots{
        {L"shell", 200, true, false}, {L"gone", 900, true, false}, {L"linux", 0, true, true}};
    const std::vector<std::optional<std::uint64_t>> pinned{2'000, std::nullopt, std::nullopt};
    JobMap map(roots, pinned);
    const std::unordered_map<std::uint32_t, ProcessFigures> processes{
        {200, Figures(L"cmd", 1.0, 10.0, 50)},
        {201, Figures(L"python", 30.0, 1'000.0, 4'000)},
        {202, Figures(L"python", 20.0, 500.0, 3'000)},
        {300, Figures(L"chrome", 5.0, 700.0, 100)},
        {301, Figures(L"chrome", 6.0, 300.0, 900)},
        {77, Figures(L"vm|wsl", 9.0, 2'000.0, 0, true)},
    };
    const std::uint32_t measured = Bit(Column::Cpu) | Bit(Column::Ram);
    const auto totals = gtg::topapp::Total(
        roots, processes, measured,
        [&](const std::uint32_t pid, const ProcessFigures& held) {
            return map.Of(pid, held.wsl, tree);
        },
        map);
    const auto cpu = static_cast<std::size_t>(Column::Cpu);
    const auto ram = static_cast<std::size_t>(Column::Ram);
    const auto gpu = static_cast<std::size_t>(Column::Gpu);
    const auto& shell = totals.jobs[0];
    Require(shell.key == L"shell" && shell.processes == 3, "the job's three processes");
    Require(shell.values[cpu] == 51.0, "CPU is summed");
    Require(shell.values[ram] == 1'510.0 + 4'000.0,
            "RAM is the private memory summed plus the largest shareable part");
    Require(!shell.values[gpu], "a column the sweep did not measure stays empty");
    const auto& gone = totals.jobs[1];
    Require(gone.processes == 0 && std::none_of(gone.values.begin(), gone.values.end(),
                                                [](const auto& v) { return v.has_value(); }),
            "a gone root shows no figures, not zeros");
    const auto& linux_job = totals.jobs[2];
    Require(linux_job.processes == 1 && linux_job.values[ram] == 2'000.0,
            "the only WSL job holds WSL's row");
    Require(totals.outside[cpu].at(L"chrome") == 11.0 &&
                totals.outside[ram].at(L"chrome") == 1'000.0 + 900.0 &&
                totals.outside[cpu].count(L"python") == 0,
            "outside the jobs, apps are totalled by the same rules, without the jobs' processes");

    // A live job with nothing measured yet still says zero where measured.
    const JobRoots idle{{L"idle", 300, false, false}};
    const std::vector<std::optional<std::uint64_t>> pin_idle{3'000};
    JobMap idle_map(idle, pin_idle);
    const std::unordered_map<std::uint32_t, ProcessFigures> none;
    const auto quiet = gtg::topapp::Total(
        idle, none, measured,
        [&](const std::uint32_t pid, const ProcessFigures& held) {
            return idle_map.Of(pid, held.wsl, tree);
        },
        idle_map);
    Require(quiet.jobs[0].processes == 0 && quiet.jobs[0].values[cpu] == 0.0 &&
                quiet.jobs[0].values[ram] == 0.0,
            "a live job holding nothing measured reads zero");
}

void TestCkpJobLeader() {
    using gtg::topapp::Dominance;
    using gtg::topapp::JobCandidates;
    using gtg::topapp::JobFigures;
    using gtg::topapp::JobNamed;
    using gtg::topapp::JobTotals;
    using gtg::topapp::Leader;
    const auto ram = static_cast<std::size_t>(Column::Ram);
    const auto totals_with = [&](const double job, const double app) {
        JobTotals totals;
        JobFigures figures;
        figures.key = L"model";
        figures.processes = 2;
        figures.values[ram] = job;
        totals.jobs.push_back(figures);
        totals.outside[ram][L"chrome"] = app;
        totals.outside[ram][L"explorer"] = 10.0;
        return totals;
    };
    Require(JobNamed(gtg::topapp::JobCandidate(L"model")) == L"model" &&
                !JobNamed(L"c:\\windows\\explorer.exe") && !JobNamed(L""),
            "a job's candidate is told from an app's");

    // A dominant job is named after two agreeing sweeps, as an app is.
    Leader leader(Dominance::ShareOfTotal);
    const auto dominant = totals_with(100.0, 20.0);
    Require(!leader.Update(1'000, JobCandidates(dominant, Column::Ram)), "one sweep names nothing");
    const auto& named = leader.Update(2'000, JobCandidates(dominant, Column::Ram));
    Require(named && JobNamed(*named) == L"model", "a dominant job is named");

    // An app outside the jobs that is the dominant one names no job.
    Leader other(Dominance::ShareOfTotal);
    const auto app_wins = totals_with(5.0, 100.0);
    (void)other.Update(1'000, JobCandidates(app_wins, Column::Ram));
    const auto& shown = other.Update(2'000, JobCandidates(app_wins, Column::Ram));
    Require(shown && !JobNamed(*shown), "a dominant app outside the jobs names no job");

    // Load spread out names nothing.
    Leader spread(Dominance::ShareOfTotal);
    JobTotals even;
    for (int i = 0; i < 6; ++i) {
        JobFigures f;
        f.key = L"j" + std::to_wstring(i);
        f.values[ram] = 10.0;
        even.jobs.push_back(f);
    }
    (void)spread.Update(1'000, JobCandidates(even, Column::Ram));
    Require(!spread.Update(2'000, JobCandidates(even, Column::Ram)),
            "no job is named when none is dominant");

    // A job without figures is not a candidate.
    JobTotals blank;
    blank.jobs.push_back(JobFigures{L"gone", 0, {}});
    Require(JobCandidates(blank, Column::Ram).empty(), "a job that cannot be told is no candidate");
}

// The sampler's own thread, grouping this machine's processes: this test
// process as a tree job, with a child it starts.
void TestCkpSamplerJobs() {
    using gtg::topapp::JobFigures;
    using gtg::topapp::Result;
    wchar_t command[] = L"cmd.exe /c ping -n 8 127.0.0.1 >nul";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    Require(CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                           nullptr, &startup, &child) != FALSE,
            "a child process starts");
    // A process that has exited: the job naming it is gone.
    wchar_t quick[] = L"cmd.exe /c exit 0";
    PROCESS_INFORMATION ended{};
    Require(CreateProcessW(nullptr, quick, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                           nullptr, &startup, &ended) != FALSE,
            "a short process starts");
    (void)WaitForSingleObject(ended.hProcess, 5'000);
    const DWORD ended_pid = ended.dwProcessId;
    CloseHandle(ended.hThread);
    CloseHandle(ended.hProcess);

    gtg::topapp::Sampler sampler;
    Require(sampler.Start(), "the sampler thread starts");
    Require(sampler.SetJobs({{L"self", GetCurrentProcessId(), true, false},
                             {L"ended", ended_pid, true, false}}),
            "jobs are handed over");
    sampler.SetDetails(true);
    std::optional<Result> found;
    const std::uint64_t until = GetTickCount64() + 8'000;
    while (!found && GetTickCount64() < until) {
        auto result = sampler.TryRead();
        if (result && result->details && !result->details->paused && result->jobs.size() == 2 &&
            result->jobs[0].processes >= 2 &&
            result->jobs[0].values[static_cast<std::size_t>(Column::Cpu)].has_value()) {
            found = std::move(result);
        } else {
            Sleep(50);
        }
    }
    sampler.Stop();
    TerminateProcess(child.hProcess, 0);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    Require(found.has_value(), "the jobs' figures are published while Details is open");
    const JobFigures& self = found->jobs[0];
    const JobFigures& gone = found->jobs[1];
    Require(self.key == L"self" && self.processes >= 2,
            "this process and the child it started are the job");
    Require(self.values[static_cast<std::size_t>(Column::Ram)].value_or(0.0) > 0.0,
            "the job's RAM is read");
    Require(gone.key == L"ended" && gone.processes == 0 &&
                !gone.values[static_cast<std::size_t>(Column::Ram)],
            "a job whose process has exited shows nothing");
    for (const auto& work : found->work)
        Require(!work.has_value(), "nothing in alert names no job");
}

// --- The Work datagram ----------------------------------------------------

void TestCkpWorkWire() {
    using namespace gtg::peer;
    Require(kWorkBodyBytes == 212 && kWorkBytes == 272 && DatagramBytes(Type::Work) == kWorkBytes,
            "a work datagram has one exact size");
    Require(Sealed(Type::Work) && Sealed(Type::State) && !Sealed(Type::PairRequest),
            "work is sealed");

    HostWork work;
    work.entries.push_back({static_cast<std::uint8_t>(WorkBit(Record::Gpu) | WorkBit(Record::Vram)),
                            WorkState::Ready, L"Model server"});
    work.entries.push_back({WorkBit(Record::Cpu), WorkState::Running, L"Build"});
    const auto body = WriteWorkBody(work);
    const auto read = ReadWorkBody(body);
    Require(read && *read == work, "work reads back as written");
    const auto none = ReadWorkBody(WriteWorkBody(HostWork{}));
    Require(none && none->entries.empty(), "no job is a count of zero");

    // A title is the name field: cleaned, and cut at a character.
    const wchar_t cjk = 0x5DE5;
    HostWork wide;
    wide.entries.push_back({WorkBit(Record::Ram), WorkState::Detected, std::wstring(20, cjk)});
    const auto cut = ReadWorkBody(WriteWorkBody(wide));
    Require(cut && cut->entries.size() == 1 && cut->entries[0].title == std::wstring(16, cjk),
            "a title over 48 bytes is cut at a character");
    HostWork spoofed;
    spoofed.entries.push_back({WorkBit(Record::Gpu), WorkState::Ready,
                               std::wstring(L"  Job") + wchar_t{0x202E} + L"txt.exe  "});
    const auto clean = ReadWorkBody(WriteWorkBody(spoofed));
    Require(clean && clean->entries[0].title == L"Jobtxt.exe",
            "a direction override and the spaces around a title are not sent");

    // The writer leaves out what a receiver would refuse.
    HostWork mixed;
    mixed.entries.push_back({0, WorkState::Ready, L"no record"});
    mixed.entries.push_back(
        {static_cast<std::uint8_t>(WorkBit(Record::Fps) | WorkBit(Record::Temperature)),
         WorkState::Ready, L"no nameable record"});
    mixed.entries.push_back({WorkBit(Record::Gpu), static_cast<WorkState>(0), L"not live"});
    mixed.entries.push_back({WorkBit(Record::Gpu), static_cast<WorkState>(9), L"no such state"});
    mixed.entries.push_back({WorkBit(Record::Gpu), WorkState::Ready, L"   "});
    mixed.entries.push_back({static_cast<std::uint8_t>(WorkBit(Record::Gpu) | WorkBit(Record::Fps)),
                             WorkState::Ready, L"one"});
    for (int i = 0; i < 5; ++i)
        mixed.entries.push_back({WorkBit(Record::Cpu), WorkState::Running, L"more"});
    const auto kept = ReadWorkBody(WriteWorkBody(mixed));
    Require(kept && kept->entries.size() == kWorkEntries, "at most four entries go out");
    Require(kept->entries[0].title == L"one" && kept->entries[0].records == WorkBit(Record::Gpu),
            "entries a receiver refuses are left out, and record bits it refuses are dropped");

    // The reader refuses anything else.
    const auto at = [](const std::size_t entry, const std::size_t offset) {
        return 4 + entry * kWorkEntryBytes + offset;
    };
    const auto refused = [&](const char* what, auto change) {
        auto bytes = body;
        change(bytes);
        Require(!ReadWorkBody(bytes), std::string("refused: ") + what);
    };
    refused("a count over four", [](auto& b) { b[0] = 5; });
    refused("a count naming an empty entry", [](auto& b) { b[0] = 3; });
    refused("an entry past the count", [](auto& b) { b[0] = 1; });
    refused("the count's padding", [](auto& b) { b[2] = 1; });
    refused("an entry's padding", [&](auto& b) { b[at(0, 3)] = 1; });
    refused("an entry with no record", [&](auto& b) { b[at(0, 0)] = 0; });
    refused("an entry named for FPS", [&](auto& b) { b[at(0, 0)] |= WorkBit(Record::Fps); });
    refused("an entry named for the temperature",
            [&](auto& b) { b[at(1, 0)] |= WorkBit(Record::Temperature); });
    refused("an entry named for the network",
            [&](auto& b) { b[at(1, 0)] |= WorkBit(Record::Network); });
    refused("a state of zero", [&](auto& b) { b[at(0, 1)] = 0; });
    refused("a state past the last", [&](auto& b) { b[at(1, 1)] = kWorkStateLast + 1; });
    refused("a title that is not UTF-8", [&](auto& b) {
        b[at(0, 4)] = 0xC3;
        b[at(0, 5)] = 0x28;
    });
    refused("a byte after a title's padding", [&](auto& b) { b[at(0, 4 + 47)] = 'x'; });
    refused("a title of spaces", [&](auto& b) {
        for (std::size_t i = 0; i < kNameBytes; ++i)
            b[at(0, 4 + i)] = i < 3 ? ' ' : 0;
    });
    refused("records in an unused entry", [&](auto& b) { b[at(2, 0)] = WorkBit(Record::Gpu); });
    refused("a state in an unused entry", [&](auto& b) { b[at(3, 1)] = 3; });
    refused("padding in an unused entry", [&](auto& b) { b[at(2, 2)] = 1; });
    refused("a title in an unused entry", [&](auto& b) { b[at(3, 4 + 10)] = 'a'; });
    Require(!ReadWorkBody(std::span(body).first(kWorkBodyBytes - 1)), "refused: a short body");
    std::vector<std::uint8_t> long_body(body.begin(), body.end());
    long_body.push_back(0);
    Require(!ReadWorkBody(long_body), "refused: a long body");

    // Sealed, under one direction's key.
    Crypto crypto;
    Require(crypto.Load(), "crypto loads");
    Key pair_key{};
    pair_key.fill(0x42);
    SealedHeader header;
    header.sender = 0x1234;
    header.salt.fill(0x11);
    header.sequence = 7;
    header.sent_ms = 1'790'000'000'000;
    const auto key = DirectionKey(crypto, pair_key, header.salt, 0x1234, 0x5678);
    const auto back = DirectionKey(crypto, pair_key, header.salt, 0x5678, 0x1234);
    Require(key && back, "direction keys");
    const auto sealed = SealWork(crypto, *key, header, work);
    Require(sealed.has_value(), "work seals");
    const auto head = ReadSealedHeader(*sealed);
    Require(head && head->type == Type::Work && head->sequence == 7, "its header reads");
    const auto opened = OpenSealed(crypto, *key, *head, *sealed);
    Require(opened.authentic && opened.work && *opened.work == work && !opened.state,
            "and it opens to the same work");
    Require(!OpenSealed(crypto, *back, *head, *sealed).authentic,
            "the other direction's key does not open it");
    for (std::size_t i = 0; i < sealed->size(); ++i) {
        auto bad = *sealed;
        bad[i] ^= 0x20;
        const auto bad_head = ReadSealedHeader(bad);
        if (!bad_head) continue;
        Require(!OpenSealed(crypto, *key, *bad_head, bad).authentic,
                "any byte changed in a work datagram is refused");
    }

    // Authentic, but not work this version reads: nothing of it is used.
    auto wrong = body;
    wrong[0] = 5;
    std::array<std::uint8_t, kWorkBytes> forged{};
    const auto forged_head =
        WriteSealedHeader({Type::Work, 0x1234, header.salt, 8, header.sent_ms});
    std::copy(forged_head.begin(), forged_head.end(), forged.begin());
    Require(
        crypto.Seal(*key, Nonce(8), forged_head, wrong,
                    std::span(forged).subspan(kSealedHeaderBytes, kWorkBodyBytes),
                    std::span(forged).subspan<kSealedHeaderBytes + kWorkBodyBytes, kTagBytes>()),
        "a wrong body seals");
    const auto forged_read = ReadSealedHeader(forged);
    const auto forged_open = OpenSealed(crypto, *key, *forged_read, forged);
    Require(forged_open.authentic && !forged_open.work,
            "a sealed body that is not work is authentic and carries nothing");

    // A GTG without the type: an unknown type has no size, so its prefix is
    // refused before anything else is read.
    auto unknown = *sealed;
    unknown[3] = 8;
    Require(!ReadPrefix(unknown) && !ReadSealedHeader(unknown),
            "a type this version does not know is dropped by its prefix");
}

// --- The block under Details ----------------------------------------------

void TestCkpBlockGeometry() {
    using namespace gtg::tray::details;
    const auto block_at = [](const float height) {
        return MakeWorkBlock(MakeGeometry(388.0F, height, 10));
    };
    const auto tall = block_at(452.0F);
    Require(tall && tall->lines == 4, "the 452 dip window has room for the heading and four lines");
    const auto short_window = block_at(405.0F);
    Require(short_window && short_window->lines == 1, "the 405 dip window, one line");
    Require(!block_at(390.0F) && block_at(391.0F) && block_at(391.0F)->lines == 1,
            "no block unless the heading and one line fit");
    Require(!block_at(330.0F), "a window whose rows take everything has none");
    for (float height = 280.0F; height <= 1200.0F; height += 1.0F) {
        const Geometry g = MakeGeometry(388.0F, height, 10);
        const auto block = MakeWorkBlock(g);
        if (!block) continue;
        Require(g.rows == 10 && g.row_height == kRowHeightDip,
                "a block only under ten rows at their full height");
        Require(block->heading.y >= RowAt(g, 9).Bottom(), "the block never overlaps the rows");
        Require(block->lines >= 1 &&
                    WorkLineAt(*block, block->lines - 1).Bottom() <= g.footer.y - 2.0F + 0.001F,
                "its lines end above the footer");
    }
    const Box first = WorkLineAt(*tall, 0);
    Require(WorkLineIndexAt(*tall, first.x + 10.0F, first.y + 1.0F) == 0 &&
                WorkLineIndexAt(*tall, first.x + 10.0F, first.y - 1.0F) == -1 &&
                WorkLineIndexAt(*tall, first.x - 1.0F, first.y + 1.0F) == -1 &&
                WorkLineIndexAt(*tall, first.x + 10.0F, WorkLineAt(*tall, 3).Bottom() + 1.0F) == -1,
            "a point finds the line under it, and nothing outside the lines");
}

void TestCkpBlockView() {
    using namespace gtg::tray::details;
    using gtg::ckp::Job;
    using gtg::ckp::JobState;
    using gtg::topapp::Bit;
    using gtg::topapp::Column;
    using gtg::topapp::Record;
    std::vector<Job> jobs(4);
    jobs[0].id = L"model";
    jobs[0].title = L"Model server";
    jobs[0].state = JobState::Ready;
    jobs[0].pid = 10;
    jobs[0].started_ms = 1'000;
    jobs[1].id = L"build";
    jobs[1].title = L"Build";
    jobs[1].state = JobState::Running;
    jobs[2].id = L"gone";
    jobs[2].title = L"Gone";
    jobs[2].state = JobState::NotLive;
    jobs[3].id = L"agent";
    jobs[3].title = L"Agent";
    jobs[3].state = JobState::Starting;
    std::vector<gtg::topapp::JobFigures> figures(2);
    figures[0].key = L"model";
    figures[0].values[static_cast<std::size_t>(Column::Cpu)] = 5.0;
    figures[0].values[static_cast<std::size_t>(Column::Ram)] = 2.0e9;
    figures[1].key = L"agent";
    figures[1].values[static_cast<std::size_t>(Column::Cpu)] = 5.0;
    std::array<std::optional<std::wstring>, gtg::topapp::kRecordCount> named{};
    named[static_cast<std::size_t>(Record::Ram)] = L"model";
    named[static_cast<std::size_t>(Record::Gpu)] = L"build";

    Require(!MakeWorkView(false, jobs, figures, named, Bit(Record::Ram)).present &&
                MakeWorkView(false, jobs, figures, named, Bit(Record::Ram)).lines.empty(),
            "cmdkeeper absent: no block");
    const WorkView view = MakeWorkView(true, jobs, figures, named, Bit(Record::Ram));
    Require(view.present && view.lines.size() == 3, "every live job has a line, and only those");
    Require(view.lines[0].summed && view.lines[0].pid == 10u &&
                view.lines[0].values[static_cast<std::size_t>(Column::Ram)] == 2.0e9 &&
                !view.lines[1].summed,
            "a line takes its job's sums by id");
    Require(view.lines[0].raised == Bit(Record::Ram) && view.lines[1].raised == 0,
            "a job is raised for a record in alert that names it, and not for one that is not");

    const auto by_cpu = WorkOrder(view, Column::Cpu);
    Require(by_cpu.size() == 3 && by_cpu[0] == 2 && by_cpu[1] == 0 && by_cpu[2] == 1,
            "sorted by the column, ties by title, lines without a figure last");
    const auto by_ram = WorkOrder(view, Column::Ram);
    Require(by_ram[0] == 0, "and by another column");
    Require(MakeWorkView(true, {}, {}, {}, 0).present &&
                MakeWorkView(true, {}, {}, {}, 0).lines.empty(),
            "cmdkeeper with no live job: the heading alone");

    Require(FormatUptime(42'000) == L"42s" && FormatUptime(17 * 60'000 + 5'000) == L"17m" &&
                FormatUptime((3 * 60 + 12) * 60'000LL) == L"3h12m" &&
                FormatUptime((4 * 24 + 5) * 3'600'000LL) == L"4d05h" && FormatUptime(-5) == L"0s",
            "uptimes");
    Require(WorkHover(view.lines[0]) == L"ckp model · ready · pid 10" &&
                WorkHover(view.lines[1]) == L"ckp build · running",
            "the footer names the job as cmdkeeper does");
}

// --- The Host View line ----------------------------------------------------

void TestCkpHostViewWork() {
    using namespace gtg::tray::host_view;
    using namespace gtg::peer;
    const std::uint64_t now = 1'000'000;
    Table table;
    HostRow row;
    row.peer = 7;
    row.name = L"Host-7";
    row.heard.state_ms = now - 500;
    HostState state;
    state.protection = Protection::Normal;
    state.records[static_cast<std::size_t>(Record::Ram)].raised = true;
    state.records[static_cast<std::size_t>(Record::Ram)].value = 97.0F;
    row.state = state;
    HostWork work;
    work.entries.push_back({static_cast<std::uint8_t>(WorkBit(Record::Ram) | WorkBit(Record::Gpu)),
                            WorkState::Ready, L"Model server"});
    row.work = work;
    row.work_ms = now - 1'000;
    table.hosts.push_back(row);
    const Sessions sessions;

    const auto host_of = [&](const Table& t) {
        return MakeHosts(t, now, sessions).front();
    };
    const Host host = host_of(table);
    Require(host.work.size() == 1, "fresh work reaches the host");
    const auto lines = WorkLines(host);
    Require(lines.size() == 1 && lines[0].find(L"Model server") != std::wstring::npos &&
                lines[0].find(L"RAM") != std::wstring::npos &&
                lines[0].find(L"GPU") == std::wstring::npos,
            "the line names the job with the records its state shows raised, and only those");

    Host quiet = host;
    quiet.work.clear();
    const Assessment with = Assess(host);
    const Assessment without = Assess(quiet);
    Require(with.verdict == without.verdict && with.badge == without.badge &&
                with.reasons.size() == without.reasons.size() + 1,
            "the line adds who, and changes nothing of how bad");

    Table stale = table;
    stale.hosts[0].work_ms = now - kWorkShownForMs - 1;
    Require(host_of(stale).work.empty() && WorkLines(host_of(stale)).empty(),
            "work older than 3 s is not shown");
    Table unraised = table;
    unraised.hosts[0].state->records[static_cast<std::size_t>(Record::Ram)].raised = false;
    Require(WorkLines(host_of(unraised)).empty(),
            "a job whose records the state does not show raised is not shown");
    Table late = table;
    late.hosts[0].heard.state_ms = now - kDimAfterMs - 500;
    late.hosts[0].work_ms = now;
    Require(WorkLines(host_of(late)).empty(), "only while the host is online");
    Table gone = table;
    gone.hosts[0].heard.goodbye_ms = now - 100;
    Require(WorkLines(host_of(gone)).empty(), "not once it said goodbye");
}

}  // namespace

std::vector<std::pair<std::string, std::function<void()>>> CkpTests() {
    return {
        {"CkpStatusReadsTheSchema", TestCkpStatusReadsTheSchema},
        {"CkpStatusRefusals", TestCkpStatusRefusals},
        {"CkpPipeName", TestCkpPipeName},
        {"CkpPipeClient", TestCkpPipeClient},
        {"CkpWatcherThread", TestCkpWatcherThread},
        {"CkpJobAttribution", TestCkpJobAttribution},
        {"CkpJobTotals", TestCkpJobTotals},
        {"CkpJobLeader", TestCkpJobLeader},
        {"CkpSamplerJobs", TestCkpSamplerJobs},
        {"CkpWorkWire", TestCkpWorkWire},
        {"CkpBlockGeometry", TestCkpBlockGeometry},
        {"CkpBlockView", TestCkpBlockView},
        {"CkpHostViewWork", TestCkpHostViewWork},
    };
}
