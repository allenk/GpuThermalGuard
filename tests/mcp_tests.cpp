// The parts of gtg-mcp.exe, and what the person allows as it is stored.
//
// Nothing here touches a real card, a running GTG, the real System log or the
// real HKLM: the card and the log are variables, no pipe of the name asked for
// exists, and HKLM is turned to a key of this program's own for as long as it
// runs.

#include <windows.h>

#include <sddl.h>
#include <winevt.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "agent/protocol.hpp"
#include "agent/server.hpp"
#include "mcp/card.hpp"
#include "mcp/driver_log.hpp"
#include "mcp/measure.hpp"
#include "mcp/session.hpp"
#include "mcp/setup.hpp"
#include "mcp/tools.hpp"
#include "mcp/versions.hpp"
#include "settings/settings.hpp"
#include "update/json.hpp"
#include "update/preconditions.hpp"

namespace {

using namespace gtg::mcp;
namespace json = gtg::update::json;
namespace settings = gtg::settings;
using settings::AgentPreference;

void Require(const bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

bool WaitFor(const std::function<bool()>& condition, const int milliseconds = 5'000) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(milliseconds);
    while (!condition()) {
        if (GetTickCount64() >= deadline) return false;
        Sleep(2);
    }
    return true;
}

json::Value ReadJson(const std::string& text) {
    json::Limits limits;
    limits.max_bytes = 1024 * 1024;
    limits.max_depth = 32;
    limits.max_string_bytes = 256 * 1024;
    auto parsed = json::Parse(text, limits);
    Require(parsed.value.has_value(), "well-formed JSON (" + parsed.error + "): " + text);
    return *parsed.value;
}

const json::Value& At(const json::Value& object, const std::string_view name) {
    const json::Value* found = object.Find(name);
    Require(found != nullptr, "has " + std::string(name));
    return *found;
}

// HKLM for this process, turned to a fresh key under HKCU.
class OwnMachineKey {
public:
    OwnMachineKey()
        : path_(std::format(L"Software\\GtgMcpTests-{}-{}", GetCurrentProcessId(),
                            GetTickCount64())) {
        Require(RegCreateKeyExW(HKEY_CURRENT_USER, path_.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS,
                                nullptr, &key_, nullptr) == ERROR_SUCCESS,
                "a key of the test's own");
        Require(RegOverridePredefKey(HKEY_LOCAL_MACHINE, key_) == ERROR_SUCCESS, "HKLM is turned");
    }

    ~OwnMachineKey() {
        (void)RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
        RegCloseKey(key_);
        (void)RegDeleteTreeW(HKEY_CURRENT_USER, path_.c_str());
    }

    OwnMachineKey(const OwnMachineKey&) = delete;
    OwnMachineKey& operator=(const OwnMachineKey&) = delete;

    void Set(const wchar_t* path, const wchar_t* name, const DWORD value) const {
        const std::wstring full = path_ + L"\\" + path;
        Require(RegSetKeyValueW(HKEY_CURRENT_USER, full.c_str(), name, REG_DWORD, &value,
                                sizeof(value)) == ERROR_SUCCESS,
                "a value is planted");
    }

    // Who may do what with a key, as HKLM has it for other programs.
    void Allow(const wchar_t* path, const wchar_t* sddl) const {
        const std::wstring full = path_ + L"\\" + path;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        HKEY key = nullptr;
        const bool done =
            ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &descriptor,
                                                                 nullptr) &&
            RegOpenKeyExW(HKEY_CURRENT_USER, full.c_str(), 0, WRITE_DAC, &key) == ERROR_SUCCESS &&
            RegSetKeySecurity(key, DACL_SECURITY_INFORMATION, descriptor) == ERROR_SUCCESS;
        if (key != nullptr) RegCloseKey(key);
        LocalFree(descriptor);
        Require(done, "the key's rights are set");
    }

private:
    std::wstring path_;
    HKEY key_{};
};

constexpr wchar_t kGtg[] = L"SOFTWARE\\GpuThermalGuard";
constexpr wchar_t kAgent[] = L"SOFTWARE\\GpuThermalGuard\\Agent";

void PlantSettings(const OwnMachineKey& machine) {
    machine.Set(kGtg, L"NormalPowerWatts", 350);
    machine.Set(kGtg, L"SafePowerWatts", 250);
    machine.Set(kGtg, L"TriggerTemperatureC", 85);
    machine.Set(kGtg, L"AutoRestore", 1);
}

// --- What the person allows, as stored ---------------------------------------------------

void TestAllowsNothingUntilTicked() {
    const OwnMachineKey machine;
    Require(settings::LoadAgentPreference() == AgentPreference{},
            "nothing stored, nothing allowed");
    machine.Set(kAgent, L"Allowed", 0);
    Require(settings::LoadAgentPreference() == AgentPreference{}, "zero allows nothing");
}

void TestPreferenceRoundTrip() {
    const OwnMachineKey machine;
    std::wstring error;
    for (const AgentPreference& wanted :
         {AgentPreference{true, false, false, false, 0, 0},
          AgentPreference{true, true, false, false, 250, 450},
          AgentPreference{false, false, true, false, 0, 0},
          AgentPreference{false, false, false, true, 0, 0},
          AgentPreference{true, true, true, true, 150, 600}, AgentPreference{}}) {
        Require(settings::SaveAgentPreference(wanted, error), "saved");
        Require(settings::LoadAgentPreference() == wanted, "and read back as it was");
    }
}

void TestPreferenceNeedsARange() {
    const OwnMachineKey machine;
    std::wstring error;
    Require(
        !settings::SaveAgentPreference({true, true, false, false, 0, 0}, error) && !error.empty(),
        "tuning without a range is not saved");
    Require(settings::LoadAgentPreference() == AgentPreference{}, "and nothing of it is kept");

    machine.Set(kAgent, L"Allowed", 0b1111);
    Require(!settings::LoadAgentPreference().tune, "no range stored, no tuning");
    Require(settings::LoadAgentPreference().read, "the rest stands");
    machine.Set(kAgent, L"MinimumWatts", 450);
    machine.Set(kAgent, L"MaximumWatts", 250);
    Require(!settings::LoadAgentPreference().tune, "nor with one that is upside down");
    machine.Set(kAgent, L"MinimumWatts", 0);
    Require(!settings::LoadAgentPreference().tune, "nor from zero");
    machine.Set(kAgent, L"MinimumWatts", 250);
    machine.Set(kAgent, L"MaximumWatts", 10'001);
    Require(!settings::LoadAgentPreference().tune, "nor past what any card takes");
    machine.Set(kAgent, L"MaximumWatts", 450);
    Require(settings::LoadAgentPreference() == AgentPreference{true, true, true, true, 250, 450},
            "a right one counts");
}

// A save that cannot be made changes nothing, and what is allowed from then on
// is only what both the old and the new allow.
void TestPreferenceThatCannotBeSaved() {
    const OwnMachineKey machine;
    std::wstring error;
    const AgentPreference before{true, true, false, true, 200, 500};
    Require(settings::SaveAgentPreference(before, error), "saved");

    const AgentPreference after{true, true, true, false, 300, 600};
    machine.Allow(kAgent, L"D:P(A;;KR;;;WD)");
    const bool saved = settings::SaveAgentPreference(after, error);
    const AgentPreference stored = settings::LoadAgentPreference();
    machine.Allow(kAgent, L"D:P(A;;KA;;;WD)");
    Require(!saved && !error.empty(), "the refusal is told");
    Require(stored == before, "and what was stored still is");

    const AgentPreference both = settings::Narrower(before, after);
    Require(both == AgentPreference{true, true, false, false, 300, 500},
            "what both allow, in the range both allow");
    Require(!settings::Narrower({true, true, false, false, 100, 200},
                                {true, true, false, false, 300, 400})
                 .tune,
            "two ranges that do not meet leave no tuning");
    Require(settings::Narrower(before, before) == before, "nothing changed, nothing lost");
}

// --- The measurement ---------------------------------------------------------------------

CardReading Reading(const unsigned int watts) {
    CardReading reading;
    reading.power_mw = watts * 1'000;
    reading.limit_mw = 350'000;
    reading.temperature_c = 60;
    reading.load_percent = 100;
    reading.graphics_mhz = 2'000;
    reading.memory_mhz = 14'000;
    reading.held_down = CardReading::HeldDown{};
    return reading;
}

void Has(const std::string& text, const std::string& part) {
    Require(text.find(part) != std::string::npos, "has " + part + ": " + text);
}

void TestMeasurement() {
    // 300 W for 4 s and then falling to 100 W, as the samples have it; the
    // card's counter knows of a peak between them.
    Measurement measurement(5'000'000);
    measurement.Add(0.0, Reading(300));
    CardReading hot = Reading(300);
    hot.temperature_c = 81;
    hot.graphics_mhz = 1'500;
    hot.limit_mw = 300'000;
    hot.held_down = CardReading::HeldDown{true, false, false};
    measurement.Add(2.0, hot);
    hot.held_down = CardReading::HeldDown{true, true, false};
    measurement.Add(4.0, hot);
    measurement.Add(5.0, Reading(100));

    const std::string text = measurement.Json(6'500'000);
    (void)ReadJson(text);
    Has(text, "\"seconds\":5.0");
    Has(text, "\"readings\":4");
    Has(text, "\"energy_j\":1500.0");
    Has(text, "\"energy_from\":\"card_counter\"");
    Has(text, "\"average_power_w\":300.0");
    Has(text, "\"sampled_average_power_w\":250.0");
    Has(text, "\"peak_power_w\":300.0");
    Has(text, "\"lowest_power_limit_w\":300.0");
    Has(text, "\"highest_power_limit_w\":350.0");
    Has(text, "\"peak_temperature_c\":81.0");
    Has(text, "\"lowest_graphics_clock_mhz\":1500.0");
    Has(text, "\"by_power_cap_percent\":50.0");
    Has(text, "\"by_heat_percent\":25.0");
    Has(text, "\"by_hardware_percent\":0.0");
}

void TestMeasurementWithoutACounter() {
    Measurement measurement(std::nullopt);
    CardReading reading = Reading(300);
    reading.held_down.reset();
    measurement.Add(0.0, reading);
    measurement.Add(2.0, reading);
    reading.power_mw = 100'000;
    measurement.Add(4.0, reading);
    std::string text = measurement.Json(std::nullopt);
    Has(text, "\"energy_j\":1000.0");
    Has(text, "\"energy_from\":\"sampled_power\"");
    Has(text, "\"average_power_w\":250.0");
    Has(text, "\"by_power_cap_percent\":null");

    // A counter that went backwards is a driver that was loaded again.
    Measurement restarted(9'000'000);
    restarted.Add(0.0, Reading(200));
    restarted.Add(1.0, Reading(200));
    text = restarted.Json(1'000);
    Has(text, "\"energy_j\":200.0");
    Has(text, "\"energy_from\":\"sampled_power\"");
}

// --- A card and a machine made of variables ----------------------------------------------

struct FakeCard {
    std::atomic<unsigned int> limit_w{600};
    std::atomic<bool> gone{false};
    std::atomic<int> reads{0};
    std::atomic<int> energy_reads{0};
    std::string absent;  // why there is none
};

class StandInCard final : public Card {
public:
    explicit StandInCard(FakeCard& card) : card_(card) {}

    CardFacts Facts() override { return {"Stand-in \x01 card", 150'000, 600'000, 600'000}; }

    CardReading Read() override {
        ++card_.reads;
        if (card_.gone) return {};
        CardReading reading = Reading(40);
        reading.limit_mw = card_.limit_w * 1'000;
        return reading;
    }

    std::optional<std::uint64_t> Energy() override {
        // As the real one: reading it adds to it.
        return 1'000'000ULL + 500ULL * ++card_.energy_reads;
    }

private:
    FakeCard& card_;
};

struct Machine {
    OwnMachineKey key;
    FakeCard card;
    // Nothing: it cannot be told.
    std::optional<bool> gtg_runs{false};

    [[nodiscard]] Surroundings Here() {
        Surroundings surroundings;
        surroundings.pipe.name =
            std::format(L"\\\\.\\pipe\\gtg-mcp-tests-{}-nobody", GetCurrentProcessId());
        surroundings.pipe.administrators_own = false;
        surroundings.open_card = [this] {
            OpenedCard opened;
            opened.problem = card.absent;
            if (card.absent.empty()) opened.card = std::make_unique<StandInCard>(card);
            return opened;
        };
        surroundings.gtg_runs = [this] {
            return gtg_runs;
        };
        return surroundings;
    }
};

ToolResult Run(const Tools& tools, const std::string_view name,
               const std::string& arguments = "{}") {
    const Tool* tool = Tools::Find(name);
    Require(tool != nullptr, "there is a tool " + std::string(name));
    const json::Value given = ReadJson(arguments);
    return tools.Call(*tool, &given, {});
}

// --- Without GTG -------------------------------------------------------------------------

void TestStatusWhileGtgIsClosed() {
    Machine machine;
    PlantSettings(machine.key);
    const Tools tools(machine.Here());

    ToolResult result = Run(tools, "gtg_status");
    json::Value status = ReadJson(result.json);
    Require(!result.error, "it is an answer, not a failure");
    Require(At(status, "gtg").text == "not_running", "says it is closed");
    Require(
        At(status, "protected").kind == json::Value::Kind::Bool && !At(status, "protected").boolean,
        "and that nothing protects");
    const std::string message = At(status, "message").text;
    Has(message, "not running");
    Has(message, "Nothing protects the card");
    Has(message, "The card is at 600 W; the saved working limit is 350 W.");
    Has(result.json, "\"power_limit_w\":600.0");
    Require(At(At(status, "settings"), "working_limit_w").integer == 350, "the saved limit");
    Require(At(At(status, "card"), "name").text == "Stand-in  card", "the name is cleaned");
    for (const char* gtgs : {"captured_at", "displayed_fps", "fps_kind", "fps_captured_at"}) {
        Require(At(status, gtgs).kind == json::Value::Kind::Null,
                std::string(gtgs) + " is GTG's to give");
    }

    // GTG is there and says nothing: whether it protects is not known.
    machine.gtg_runs = true;
    status = ReadJson(Run(tools, "gtg_status").json);
    Require(At(status, "gtg").text == "not_opened_to_agents", "nothing is ticked");
    Require(At(status, "protected").kind == json::Value::Kind::Null,
            "unknown is not a yes or a no");
    Has(At(status, "message").text, "tray icon menu > Agent access");
    machine.key.Set(kAgent, L"Allowed", 1);
    status = ReadJson(Run(tools, "gtg_status").json);
    Require(At(status, "gtg").text == "not_answering", "ticked, and yet no answer");
    Require(At(status, "protected").kind == json::Value::Kind::Null, "still not known");
}

// Windows does not show a program in a sandbox what else runs.
void TestWhereGtgCannotBeSeen() {
    Machine machine;
    PlantSettings(machine.key);
    machine.gtg_runs = std::nullopt;
    const Tools tools(machine.Here());

    const ToolResult result = Run(tools, "gtg_status");
    const json::Value status = ReadJson(result.json);
    Require(!result.error && At(status, "gtg").text == "cannot_tell", "says so: " + result.json);
    Require(At(status, "protected").kind == json::Value::Kind::Null, "and claims neither");
    const std::string& message = At(status, "message").text;
    Has(message, "outside the sandbox");
    Require(message.find("Nothing protects") == std::string::npos &&
                message.find("not running") == std::string::npos,
            "not that the card is unprotected: " + message);
    Has(result.json, "\"power_limit_w\":600.0");

    const ToolResult hosts = Run(tools, "gtg_hosts");
    Require(hosts.error && At(ReadJson(hosts.json), "error").text == "cannot_tell",
            "nor does another tool: " + hosts.json);

    // The list of programs itself: a name nobody has, then this program's own.
    wchar_t self[MAX_PATH]{};
    Require(GetModuleFileNameW(nullptr, self, MAX_PATH) != 0, "this program");
    const std::wstring own = std::filesystem::path(self).filename();
    const std::wstring nobody = std::format(L"gtg-nobody-{}.exe", GetCurrentProcessId());
    Require(ProgramRuns(nobody.c_str()) == false, "a whole list without it: it does not run");
    Require(!ProgramRuns(nobody.c_str(), nobody.c_str()), "a list with holes tells nothing");
    Require(ProgramRuns(own.c_str(), nobody.c_str()) == true, "unless it is in what is shown");
}

void TestStatusWithoutACard() {
    Machine machine;
    machine.card.absent = "There is no NVIDIA driver on this machine.";
    const Tools tools(machine.Here());
    const ToolResult result = Run(tools, "gtg_status");
    const json::Value status = ReadJson(result.json);
    Has(At(status, "message").text, "no NVIDIA driver");
    Require(At(status, "message").text.find("protects the card") == std::string::npos,
            "no card, nothing to protect");
    Require(At(status, "card").kind == json::Value::Kind::Null &&
                At(status, "settings").kind == json::Value::Kind::Null,
            "nothing is made up");

    const ToolResult measured = Run(tools, "gtg_measure", "{\"seconds\":1}");
    Require(measured.error && At(ReadJson(measured.json), "error").text == "no_gpu",
            "nothing to measure");
}

void TestOthersWhileGtgIsClosed() {
    Machine machine;
    const Tools tools(machine.Here());
    for (const auto& [name, arguments] : std::vector<std::pair<std::string, std::string>>{
             {"gtg_top_apps", "{}"},
             {"gtg_hosts", "{}"},
             {"gtg_try", "{\"working_limit_w\":300}"},
             {"gtg_apply", "{\"working_limit_w\":300}"},
             {"gtg_revert", "{}"},
             {"gtg_restore", "{}"}}) {
        const ToolResult result = Run(tools, name, arguments);
        Require(result.error && At(ReadJson(result.json), "error").text == "not_running",
                name + " says GTG is closed: " + result.json);
    }
    // The machine's own log is there whether GTG is or not.
    const ToolResult events = Run(tools, "gtg_events");
    const json::Value root = ReadJson(events.json);
    Require(!events.error && At(At(root, "gtg"), "error").text == "not_running",
            "GTG's part says so");
    Require(!At(At(root, "windows_system_log"), "readable").boolean, "no Event Log in this test");
}

// --- With a GTG of another release, or one that is being updated ---------------------------

// GTG's end of the pipe, answered by a function on a thread of its own.
class StandInGtg {
public:
    using Answers = std::function<gtg::agent::Answer(const gtg::agent::Request&)>;

    StandInGtg(const std::wstring& pipe, Answers answers) : answers_(std::move(answers)) {
        gtg::agent::Server::Options options;
        options.pipe = pipe;
        options.administrators_own = false;
        unsigned long error = 0;
        Require(server_.Start(std::move(options), error), "the stand-in's pipe opens");
        thread_ = std::thread([this] {
            while (!stop_.load()) {
                while (const auto ask = server_.Take()) {
                    ++asked_;
                    if (!silent_.load()) server_.Reply(ask->id, answers_(ask->request));
                }
                Sleep(2);
            }
        });
    }

    ~StandInGtg() {
        stop_.store(true);
        thread_.join();
        server_.Stop();
    }

    void BeSilent() { silent_.store(true); }

    [[nodiscard]] int Asked() const { return asked_.load(); }

private:
    Answers answers_;
    gtg::agent::Server server_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> silent_{false};
    std::atomic<int> asked_{0};
    std::thread thread_;
};

std::wstring NextPipe() {
    static std::atomic<int> number{0};
    return std::format(L"\\\\.\\pipe\\gtg-mcp-tests-{}-{}", GetCurrentProcessId(), ++number);
}

void TestReleases() {
    Require(ParseRelease("1.3.16") == Release{1, 3, 16}, "a release");
    for (const char* wrong : {"", "1", "1.3", "1.3.", "1.3.16.0", "v1.3.16", "1.3.16 ", "1.-3.1",
                              "1..3", "1.3.99999999999"}) {
        Require(!ParseRelease(wrong), std::string("not one: ") + wrong);
    }

    const auto older = [](const std::string& tool, const std::string& gtg) {
        const std::string notice = VersionNotice(tool, gtg);
        if (notice.empty()) return std::string();
        const auto root = ReadJson(notice);
        Require(At(root, "tool").text == tool && At(root, "gtg").text == gtg, "names both");
        const std::string& message = At(root, "message").text;
        Require(!message.empty(), "and what to do");
        return At(root, "older").text;
    };
    Require(older("1.3.15", "1.3.16") == "tool", "GTG was updated");
    Require(older("1.3.9", "1.3.10") == "tool", "by number, not by letter");
    Require(older("1.4.0", "1.3.16") == "gtg", "GTG is the older one");
    Require(older("1.3.16", "1.3.16").empty(), "the same: nothing to say");
    Require(older("1.3.16", "").empty() && older("1.3.16", "newest").empty() &&
                older("", "1.3.16").empty(),
            "nor when either is not known");

    Require(GtgRelease("{\"a\":1,\"gtg_version\":\"1.3.16\"}") == "1.3.16", "every answer says it");
    Require(GtgRelease("{\"version\":\"1.3.15\",\"state\":\"armed\"}") == "1.3.15",
            "the status of a GTG before that does");
    Require(GtgRelease("{\"hosts\":[{\"version\":\"1.3.15\"}]}").empty(),
            "another machine's is not this GTG's");
    Require(GtgRelease("{\"version\":3}").empty() && GtgRelease("{").empty(), "nothing made up");
}

void TestVersionsAreTold() {
    Machine machine;
    Surroundings here = machine.Here();
    here.pipe.name = NextPipe();
    here.version = "1.3.16";
    std::mutex mutex;
    std::string release = "1.3.17";
    const auto now_is = [&](const std::string& next) {
        std::scoped_lock lock(mutex);
        release = next;
    };
    const StandInGtg gtg(here.pipe.name, [&](const gtg::agent::Request& request) {
        std::scoped_lock lock(mutex);
        const bool refused = request.operation == gtg::agent::Operation::Restore;
        return gtg::agent::Answer{
            refused ? gtg::agent::Result::Refused : gtg::agent::Result::Ok,
            release.empty() ? "{\"a\":[]}"
                            : std::format("{{\"a\":[],\"gtg_version\":\"{}\"}}", release)};
    });
    const Tools tools(here);
    const auto told = [&](const std::string& name) {
        const auto root = ReadJson(Run(tools, name).json);
        const auto* versions = root.Find("versions");
        return versions == nullptr ? std::string() : At(*versions, "older").text;
    };

    Require(told("gtg_hosts") == "tool", "in the first answer, whichever it is");
    Require(told("gtg_hosts").empty() && told("gtg_top_apps").empty() &&
                told("gtg_restore").empty() && told("gtg_events").empty(),
            "and then not in every one");
    Require(told("gtg_status") == "tool" && told("gtg_status") == "tool", "but in every status");
    now_is("1.3.18");
    Require(told("gtg_restore") == "tool", "again after the next update, in a refusal as well");
    Require(told("gtg_restore").empty(), "once");
    now_is("1.3.12");
    Require(told("gtg_events") == "gtg", "in the events beside GTG's own part");
    Require(told("gtg_hosts").empty(), "once");
    now_is("1.3.16");
    Require(told("gtg_hosts").empty() && told("gtg_status").empty(), "the same release: never");
    now_is("");
    Require(told("gtg_hosts").empty() && told("gtg_status").empty(), "nor when it does not say");
}

void TestAnOlderGtg() {
    Machine machine;
    Surroundings here = machine.Here();
    here.pipe.name = NextPipe();
    here.version = "1.3.16";
    const StandInGtg gtg(here.pipe.name, [](const gtg::agent::Request& request) {
        const bool known = request.operation == gtg::agent::Operation::Status;
        return gtg::agent::Answer{known ? gtg::agent::Result::Ok : gtg::agent::Result::Unsupported,
                                  known ? "{\"version\":\"1.3.15\"}" : ""};
    });
    const Tools tools(here);
    for (const auto& [name, arguments] : std::vector<std::pair<std::string, std::string>>{
             {"gtg_hosts", "{}"}, {"gtg_revert", "{}"}, {"gtg_try", "{\"working_limit_w\":300}"}}) {
        const ToolResult result = Run(tools, name, arguments);
        Require(result.error && At(ReadJson(result.json), "error").text == "gtg_too_old",
                name + " is not known there: " + result.json);
    }
    const ToolResult status = Run(tools, "gtg_status");
    Require(At(At(ReadJson(status.json), "versions"), "older").text == "gtg",
            "its status says which one it is");
}

void TestReadingWaitsForAnUpdate() {
    Machine machine;
    machine.gtg_runs = true;
    Surroundings here = machine.Here();
    Require(here.update_wait == std::chrono::seconds(15), "fifteen seconds");
    here.pipe.name = NextPipe();
    here.update_wait = std::chrono::milliseconds(900);
    std::atomic<bool> updating{true};
    std::atomic<int> looked{0};
    here.update_runs = [&] {
        ++looked;
        return updating.load();
    };
    const Tools tools(here);
    ULONGLONG from = 0;
    const auto took = [&] {
        return GetTickCount64() - from;
    };
    const auto error = [](const ToolResult& result) {
        return At(ReadJson(result.json), "error").text;
    };
    const auto answer = [](const gtg::agent::Request&) {
        return gtg::agent::Answer{gtg::agent::Result::Ok, "{\"back\":true}"};
    };

    // Never comes back.
    from = GetTickCount64();
    ToolResult result = Run(tools, "gtg_hosts");
    Require(result.error && error(result) == "updating", "says what is going on: " + result.json);
    // The tick count moves in steps of up to 16 ms.
    Require(took() >= 900 - 32 && took() < 2'000, std::format("after its time, {} ms", took()));
    const auto status = ReadJson(Run(tools, "gtg_status").json);
    Require(At(status, "gtg").text == "updating" &&
                At(status, "protected").kind == json::Value::Kind::Null,
            "whether the card is protected meanwhile is not known");

    // Comes back in time.
    {
        std::optional<StandInGtg> gtg;
        std::thread restart([&] {
            Sleep(400);
            gtg.emplace(here.pipe.name, answer);
        });
        from = GetTickCount64();
        result = Run(tools, "gtg_hosts");
        const ULONGLONG waited = took();
        restart.join();
        Require(!result.error && At(ReadJson(result.json), "back").boolean,
                "answered: " + result.json);
        Require(waited >= 350 && waited < 900,
                std::format("as soon as it is there, {} ms", waited));
    }

    // A change is not kept for later, whoever comes back.
    from = GetTickCount64();
    for (const auto& [name, arguments] : std::vector<std::pair<std::string, std::string>>{
             {"gtg_try", "{\"working_limit_w\":300}"},
             {"gtg_apply", "{\"working_limit_w\":300}"},
             {"gtg_revert", "{}"},
             {"gtg_restore", "{}"}}) {
        result = Run(tools, name, arguments);
        Require(result.error && error(result) == "updating", name + ": " + result.json);
        Has(result.json, "Nothing was changed");
    }
    Require(took() < 300, std::format("at once, {} ms", took()));

    // One that GTG took and then closed on is asked once, and not called undone.
    {
        std::optional<StandInGtg> gtg;
        gtg.emplace(here.pipe.name, answer);
        gtg->BeSilent();
        std::thread close([&] {
            (void)WaitFor([&] { return gtg->Asked() == 1; });
            Sleep(50);
            Require(gtg->Asked() == 1, "asked once");
            gtg.reset();
        });
        result = Run(tools, "gtg_revert");
        close.join();
        Require(result.error && error(result) == "unknown_outcome",
                "closing on it: " + result.json);
    }

    // Closed, and no update: no waiting.
    updating = false;
    from = GetTickCount64();
    result = Run(tools, "gtg_hosts");
    Require(result.error && error(result) == "not_opened_to_agents" && took() < 300,
            std::format("{} ms: {}", took(), result.json));

    // Nor longer than the client wants.
    updating = true;
    here.update_wait = std::chrono::seconds(20);
    const Tools patient(here);
    std::stop_source stop;
    std::thread cancel([&] {
        Sleep(200);
        stop.request_stop();
    });
    from = GetTickCount64();
    result = patient.Call(*Tools::Find("gtg_hosts"), nullptr, {stop.get_token(), {}});
    cancel.join();
    Require(result.error && took() < 1'500, std::format("cancelled after {} ms", took()));
}

// The script holds the update's mutex elevated, and this program is not: Windows
// refuses to open it, which tells as much.
void TestAnElevatedUpdateIsSeen() {
    const std::wstring name = std::format(L"Local\\gtg-mcp-tests-{}", GetCurrentProcessId());
    Require(!gtg::update::UpdateRunning(name.c_str()), "no update");
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    Require(ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:(A;;GA;;;BA)(A;;GA;;;SY)", SDDL_REVISION_1, &descriptor, nullptr) != FALSE,
            "the rights an elevated program's objects get");
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
    const HANDLE mutex = CreateMutexW(&attributes, TRUE, name.c_str());
    LocalFree(descriptor);
    Require(mutex != nullptr, "the script's mutex");
    Require(gtg::update::UpdateRunning(name.c_str()), "an update");
    CloseHandle(mutex);
    Require(!gtg::update::UpdateRunning(name.c_str()), "and it is over");
}

void TestMeasureTool() {
    Machine machine;
    const Tools tools(machine.Here());
    const Tool& measure = *Tools::Find("gtg_measure");
    const json::Value two = ReadJson("{\"seconds\":2}");

    ToolContext context;
    std::vector<double> told;
    context.progress = [&](const double done, const double total) {
        Require(total == 2.0, "out of two seconds");
        told.push_back(done);
    };
    const ULONGLONG started = GetTickCount64();
    const ToolResult result = tools.Call(measure, &two, context);
    const ULONGLONG took = GetTickCount64() - started;
    Require(!result.error && took >= 1'990 && took < 3'000, "two seconds");
    Require(told.size() == 1 && told[0] >= 1.0 && told[0] < 2.0, "says once that one has passed");
    const int reads = machine.card.reads;
    Require(reads >= 15 && reads <= 22, std::format("ten readings a second: {}", reads));
    Require(machine.card.energy_reads == 2, "the energy counter is read at both ends only");

    // Called off in the middle.
    std::stop_source stop;
    context = {};
    context.stop = stop.get_token();
    std::jthread later([&] {
        Sleep(200);
        stop.request_stop();
    });
    const ULONGLONG begun = GetTickCount64();
    const json::Value long_one = ReadJson("{\"seconds\":600}");
    Require(tools.Call(measure, &long_one, context).error && GetTickCount64() - begun < 1'000,
            "ends at once");

    machine.card.gone = true;
    const ToolResult lost = tools.Call(measure, &two, {});
    Require(lost.error && At(ReadJson(lost.json), "error").text == "card_stopped_answering",
            "a card that has gone is said to have gone");
}

// --- The arguments -----------------------------------------------------------------------

void TestArguments() {
    Machine machine;
    const Tools tools(machine.Here());
    const auto refused = [&](const std::string_view name, const std::string& arguments) {
        const ToolResult result = Run(tools, name, arguments);
        return result.error && At(ReadJson(result.json), "error").text == "invalid_argument";
    };
    Require(refused("gtg_try", "{}"), "a trial needs a limit");
    Require(refused("gtg_try", "{\"working_limit_w\":\"300\"}"), "a number, not text");
    Require(refused("gtg_try", "{\"working_limit_w\":300.5}"), "a whole one");
    Require(refused("gtg_try", "{\"working_limit_w\":-1}"), "not below zero");
    Require(refused("gtg_try", "{\"working_limit_w\":4294967596}"),
            "not one that is right only once cut to 32 bits");
    Require(refused("gtg_try", "{\"working_limit_w\":300,\"minutes\":0}"), "at least a minute");
    Require(refused("gtg_try", "{\"working_limit_w\":300,\"minutes\":61}"), "at most an hour");
    Require(refused("gtg_try", "{\"working_limit_w\":300,\"forever\":true}"), "nothing unknown");
    Require(refused("gtg_apply", "{}"), "something must change");
    Require(refused("gtg_apply", "{\"auto_restore\":1}"), "true or false");
    Require(refused("gtg_measure", "{\"seconds\":601}"), "at most ten minutes");
    Require(refused("gtg_status", "{\"x\":1}"), "it takes none");
    Require(refused("gtg_revert", "[]"), "an object");
    Require(!refused("gtg_try", "{\"working_limit_w\":300}"), "the minutes may be left out");
}

void TestDefinitions() {
    int changing = 0;
    for (const Tool& tool : Tools::All()) {
        const json::Value definition = ReadJson(Tools::Definition(tool));
        Require(At(definition, "name").text == tool.name, "its name");
        Require(At(At(definition, "inputSchema"), "type").text == "object", "an object schema");
        Require(!At(At(definition, "inputSchema"), "additionalProperties").boolean, "and no more");
        const bool read_only = At(At(definition, "annotations"), "readOnlyHint").boolean;
        Require(read_only == !tool.changes, "says whether it changes anything");
        changing += tool.changes ? 1 : 0;
    }
    Require(Tools::All().size() == 9 && changing == 4, "five that read and four that change");
    const json::Value apply = ReadJson(Tools::Definition(*Tools::Find("gtg_apply")));
    Require(At(At(apply, "annotations"), "destructiveHint").boolean,
            "saving is for the person to ok");
    const json::Value trial = ReadJson(Tools::Definition(*Tools::Find("gtg_try")));
    Require(At(At(trial, "inputSchema"), "required").items.size() == 1, "one is required");
}

// --- The Windows System log --------------------------------------------------------------

struct FakeRecord {
    std::wstring provider;
    std::uint16_t id{};
    std::int64_t unix_ms{};
    std::wstring text;
    std::uint32_t code{};
};

struct FakeLog {
    std::vector<FakeRecord> records;  // newest first, as the query is
    std::size_t next{};
    bool broken{};
};

FakeLog& TheLog() {
    static FakeLog log;
    return log;
}

EVT_HANDLE WINAPI FakeContext(DWORD, LPCWSTR*, const DWORD flags) {
    return reinterpret_cast<EVT_HANDLE>(static_cast<std::uintptr_t>(0x1000 + flags));
}

EVT_HANDLE WINAPI FakeQuery(EVT_HANDLE, LPCWSTR, LPCWSTR query, const DWORD flags) {
    const std::wstring_view text = query;
    if ((flags & EvtQueryReverseDirection) == 0 || text.find(L"nvlddmkm") == text.npos) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    TheLog().next = 0;
    return reinterpret_cast<EVT_HANDLE>(static_cast<std::uintptr_t>(0x2000));
}

BOOL WINAPI FakeNext(EVT_HANDLE, const DWORD size, EVT_HANDLE* events, DWORD, DWORD,
                     DWORD* returned) {
    FakeLog& log = TheLog();
    if (log.broken) {
        SetLastError(ERROR_TIMEOUT);
        return FALSE;
    }
    DWORD count = 0;
    while (count < size && log.next < log.records.size()) {
        events[count++] = reinterpret_cast<EVT_HANDLE>(++log.next);
    }
    *returned = count;
    if (count != 0) return TRUE;
    SetLastError(ERROR_NO_MORE_ITEMS);
    return FALSE;
}

BOOL WINAPI FakeRender(const EVT_HANDLE context, const EVT_HANDLE event, DWORD, const DWORD size,
                       void* buffer, DWORD* used, DWORD* count) {
    const FakeRecord& record = TheLog().records[reinterpret_cast<std::uintptr_t>(event) - 1];
    auto* values = static_cast<EVT_VARIANT*>(buffer);
    const bool system = reinterpret_cast<std::uintptr_t>(context) ==
                        0x1000 + static_cast<std::uintptr_t>(EvtRenderContextSystem);
    *count = system ? static_cast<DWORD>(EvtSystemPropertyIdEND) : 2;
    *used = *count * sizeof(EVT_VARIANT);
    if (size < *used) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    std::memset(buffer, 0, *used);
    if (!system) {
        values[0].Type = EvtVarTypeUInt32;
        values[0].UInt32Val = record.code;
        values[1].Type = EvtVarTypeString;
        values[1].StringVal = record.text.c_str();
        return TRUE;
    }
    values[EvtSystemProviderName].Type = EvtVarTypeString;
    values[EvtSystemProviderName].StringVal = record.provider.c_str();
    values[EvtSystemEventID].UInt16Val = record.id;
    values[EvtSystemTimeCreated].FileTimeVal =
        static_cast<ULONGLONG>(record.unix_ms) * 10'000ULL + 116'444'736'000'000'000ULL;
    values[EvtSystemEventRecordId].UInt64Val = 7;
    return TRUE;
}

BOOL WINAPI FakeClose(EVT_HANDLE) {
    return TRUE;
}

const gtg::drvevent::WevtApi kFakeLogApi{nullptr,    FakeQuery,   FakeNext,
                                         FakeRender, FakeContext, FakeClose};

void TestDriverLog() {
    constexpr std::int64_t kNow = 1'798'000'000'000;
    constexpr std::int64_t kHour = 3'600'000;
    TheLog() = {};
    TheLog().records = {
        {L"nvlddmkm", 153, kNow - kHour,
         L"GPUID: 100 \x202E"
         L"evil\nline",
         0},
        {L"Microsoft-Windows-Kernel-Power", 41, kNow - 2 * kHour, L"", 0x116},
        {L"Microsoft-Windows-Kernel-Power", 41, kNow - 3 * kHour, L"", 0x133},
        {L"Display", 4101, kNow - 4 * kHour, L"nvlddmkm", 0},
        {L"nvlddmkm", 153, kNow - 8 * 24 * kHour, L"too old", 0},
        {L"nvlddmkm", 153, kNow - 9 * 24 * kHour, L"older", 0},
    };
    const DriverLog log = ReadDriverLog(&kFakeLogApi, kNow);
    Require(log.readable && !log.cut, "read to the end of the week");
    Require(log.errors == 1 && log.resets == 2, "one error and two resets");
    Require(log.entries.size() == 3 && log.entries[0].kind == gtg::drvevent::Kind::Error,
            "newest first");
    Require(log.entries[0].text == "GPUID: 100 evilline", "cleaned: " + log.entries[0].text);
    Require(log.entries[1].about_last_session, "a crash is written at the next start");

    const json::Value root = ReadJson(DriverLogJson(log));
    Require(At(root, "resets").integer == 2, "counted");
    Require(At(At(root, "events").items[1], "kind").text == "driver_reset", "called what it is");
    Require(At(At(root, "events").items[0], "at").text.ends_with("Z"), "in UTC");

    // A flood is counted and not all listed.
    TheLog().records.assign(300, {L"nvlddmkm", 153, kNow - kHour, L"again", 0});
    const DriverLog flood = ReadDriverLog(&kFakeLogApi, kNow);
    Require(flood.errors == 300 && flood.entries.size() == kDriverLogEvents, "50 of 300");

    TheLog().broken = true;
    Require(!ReadDriverLog(&kFakeLogApi, kNow).readable, "no answer is not an empty log");
    Has(DriverLogJson(ReadDriverLog(&kFakeLogApi, kNow)), "unknown");
    Require(!ReadDriverLog(nullptr, kNow).readable, "nor is a Windows without one");
    TheLog() = {};
}

// --- The conversation --------------------------------------------------------------------

// A client: what it was sent, by request.
class Client {
public:
    explicit Client(Machine& machine) : Client(Tools(machine.Here())) {}

    void Say(const std::string_view line) { session.Handle(line); }

    [[nodiscard]] std::size_t Count() {
        std::scoped_lock lock(mutex_);
        return lines_.size();
    }

    // The answer to this request, once it is there.
    json::Value Answer(const std::string& id, const int milliseconds = 5'000) {
        std::optional<json::Value> found;
        (void)WaitFor(
            [&] {
                std::scoped_lock lock(mutex_);
                for (const std::string& line : lines_) {
                    const json::Value message = ReadJson(line);
                    const json::Value* given = message.Find("id");
                    if (given == nullptr) continue;
                    const std::string text = given->IsString()
                                                 ? given->text
                                                 : std::to_string(given->integer.value_or(-1));
                    if (text == id) found = message;
                }
                return found.has_value();
            },
            milliseconds);
        Require(found.has_value(), "request " + id + " is answered");
        Require(At(*found, "jsonrpc").text == "2.0", "in JSON-RPC");
        return *found;
    }

    json::Value Last() {
        std::scoped_lock lock(mutex_);
        Require(!lines_.empty(), "something was said");
        return ReadJson(lines_.back());
    }

    std::vector<json::Value> All() {
        std::scoped_lock lock(mutex_);
        std::vector<json::Value> all;
        for (const std::string& line : lines_)
            all.push_back(ReadJson(line));
        return all;
    }

private:
    explicit Client(Tools tools)
        : tools_(std::move(tools)), session(tools_, "1.2.3", [this](const std::string_view line) {
              std::scoped_lock lock(mutex_);
              Require(line.find('\n') == std::string_view::npos, "a message is one line");
              lines_.emplace_back(line);
          }) {}

    Tools tools_;
    std::mutex mutex_;
    std::vector<std::string> lines_;

public:
    Session session;
};

int Code(const json::Value& message) {
    return static_cast<int>(At(At(message, "error"), "code").integer.value_or(0));
}

std::string Modern(const std::string& id, const std::string& method, const std::string& more = "",
                   const std::string& version = "2026-07-28") {
    return std::format(
        "{{\"jsonrpc\":\"2.0\",\"id\":{},\"method\":\"{}\",\"params\":{{{}"
        "\"_meta\":{{\"io.modelcontextprotocol/protocolVersion\":\"{}\","
        "\"io.modelcontextprotocol/clientCapabilities\":{{}},"
        "\"io.modelcontextprotocol/clientInfo\":{{\"name\":\"t\",\"version\":\"1\"}}"
        "}}}}}}",
        id, method, more, version);
}

void TestModernClient() {
    Machine machine;
    PlantSettings(machine.key);
    Client client(machine);

    client.Say(Modern("1", "server/discover"));
    const json::Value found = At(client.Answer("1"), "result");
    Require(At(found, "resultType").text == "complete", "a whole result");
    Require(At(found, "supportedVersions").items.at(0).text == "2026-07-28", "its version");
    Require(At(At(found, "capabilities"), "tools").IsObject(), "it has tools");
    Require(At(found, "ttlMs").integer && At(found, "cacheScope").text == "public", "may be kept");
    Require(
        At(At(At(found, "_meta"), "io.modelcontextprotocol/serverInfo"), "version").text == "1.2.3",
        "and says who it is");

    client.Say(Modern("\"two\"", "tools/list"));
    const json::Value list = At(client.Answer("two"), "result");
    Require(At(list, "tools").items.size() == 9 && At(list, "resultType").text == "complete",
            "nine tools, for a text id");

    client.Say(Modern("3", "tools/call", "\"name\":\"gtg_status\",\"arguments\":{},"));
    const json::Value status = At(client.Answer("3"), "result");
    Require(!At(status, "isError").boolean && At(status, "resultType").text == "complete",
            "called");
    const json::Value& content = At(status, "content").items.at(0);
    Require(At(content, "type").text == "text", "as text");
    Require(At(ReadJson(At(content, "text").text), "gtg").text == "not_running", "GTG's own JSON");

    client.Say(Modern("4", "tools/call", "\"name\":\"gtg_revert\","));
    Require(At(At(client.Answer("4"), "result"), "isError").boolean,
            "a refusal is a result the model reads");
    client.Say(Modern("5", "tools/call", "\"name\":\"gtg_format_disk\","));
    Require(Code(client.Answer("5")) == -32602, "an unknown tool is the client's mistake");
    client.Say(Modern("6", "resources/list"));
    Require(Code(client.Answer("6")) == -32601, "nothing else is offered");
    client.Say(Modern("7", "initialize", "\"protocolVersion\":\"2025-11-25\","));
    Require(At(At(client.Answer("7"), "result"), "protocolVersion").text == "2025-11-25",
            "initialize is the older way, whatever comes with it");
}

void TestModernVersions() {
    Machine machine;
    Client client(machine);
    client.Say(Modern("1", "tools/list", "", "2027-01-01"));
    const json::Value refused = client.Answer("1");
    Require(Code(refused) == -32022, "a version it does not speak");
    const json::Value& data = At(At(refused, "error"), "data");
    Require(At(data, "requested").text == "2027-01-01" &&
                At(data, "supported").items.at(0).text == "2026-07-28",
            "says which it does");

    client.Say("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}");
    Require(Code(client.Answer("2")) == -32602, "no version and no initialize");
    client.Say(
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\",\"params\":{\"_meta\":{"
        "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\"}}}");
    Require(Code(client.Answer("3")) == -32602, "nor without its capabilities");
}

void TestOlderClient() {
    Machine machine;
    Client client(machine);
    const auto open = [&](const int id, const std::string& version) {
        client.Say(
            std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"method\":\"initialize\","
                        "\"params\":{{\"protocolVersion\":\"{}\",\"capabilities\":{{}},"
                        "\"clientInfo\":{{\"name\":\"t\",\"version\":\"1\"}}}}}}",
                        id, version));
        return At(client.Answer(std::to_string(id)), "result");
    };
    const json::Value opened = open(0, "2025-11-25");
    Require(At(opened, "protocolVersion").text == "2025-11-25", "its own version");
    Require(At(At(opened, "serverInfo"), "name").text == "gtg-mcp", "says who it is");
    Require(opened.Find("resultType") == nullptr, "nothing of the newer generation");
    Require(At(open(1, "2024-11-05"), "protocolVersion").text == "2024-11-05", "the first one");
    Require(At(open(2, "2025-03-26"), "protocolVersion").text == "2024-11-05",
            "one it must not claim gets one that client knows");
    Require(At(open(3, "2099-01-01"), "protocolVersion").text == "2025-11-25", "or the newest");

    const std::size_t before = client.Count();
    client.Say("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    Require(client.Count() == before, "a notification is not answered");
    client.Say("{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/list\"}");
    const json::Value list = At(client.Answer("10"), "result");
    Require(At(list, "tools").items.size() == 9 && list.Find("ttlMs") == nullptr, "the tools");
    client.Say("{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"ping\"}");
    Require(At(client.Answer("11"), "result").items.empty(), "it is there");
    client.Say(
        "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\",\"params\":{"
        "\"name\":\"gtg_status\"}}");
    Require(At(client.Answer("12"), "result").Find("content") != nullptr, "and answers a call");
}

void TestWrongMessages() {
    Machine machine;
    Client client(machine);
    const std::vector<std::pair<std::string, int>> wrong{
        {"{", -32700},
        {"not json", -32700},
        {"\xFF\xFE", -32700},
        {"[]", -32600},
        {"42", -32600},
        {"{\"id\":1,\"method\":\"ping\"}", -32600},
        {"{\"jsonrpc\":\"2.0\",\"id\":1}", -32600},
        {"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":5}", -32600},
        {"{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"ping\"}", -32600},
        {"{\"jsonrpc\":\"2.0\",\"id\":1.5,\"method\":\"ping\"}", -32600},
        {"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\",\"params\":[]}", -32602},
    };
    std::size_t said = 0;
    for (const auto& [line, code] : wrong) {
        client.Say(line);
        Require(client.Count() == ++said, "one answer to " + line);
        Require(Code(client.Last()) == code, "the right one to " + line);
    }
    client.session.HandleOverlong();
    Require(client.Count() == ++said && Code(client.Last()) == -32600, "nor a line without end");

    client.Say("");
    client.Say("  \r");
    client.Say("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    client.Say("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/whatever\",\"params\":[]}");
    Require(client.Count() == said, "nothing to say to these");
    client.Say("{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"ping\"}\r");
    Require(client.Answer("99").Find("result") != nullptr, "and it goes on as before");
}

void TestLongCalls() {
    Machine machine;
    Client client(machine);
    client.Say(
        Modern("1", "tools/call", "\"name\":\"gtg_measure\",\"arguments\":{\"seconds\":600},"));
    // While it runs the client is still heard.
    client.Say(Modern("2", "tools/call", "\"name\":\"gtg_status\","));
    Require(client.Answer("2").Find("result") != nullptr, "another call meanwhile");
    client.Say(Modern("1", "tools/call", "\"name\":\"gtg_status\","));
    Require(Code(client.Last()) == -32600, "an id is not used twice at once");

    const std::size_t before = client.Count();
    client.Say(
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{"
        "\"requestId\":1,\"reason\":\"enough\"}}");
    Sleep(400);
    Require(client.Count() == before, "nothing more is said about a call that was called off");
    client.Say(Modern("1", "tools/call", "\"name\":\"gtg_status\","));
    Require(
        WaitFor([&] { return client.Count() > before; }) && client.Last().Find("result") != nullptr,
        "and its id is free again");

    // More than it runs at once.
    for (int id = 20; id < 29; ++id) {
        client.Say(Modern(std::to_string(id), "tools/call",
                          "\"name\":\"gtg_measure\",\"arguments\":{\"seconds\":600},"));
    }
    Require(At(At(client.Answer("28"), "result"), "isError").boolean, "the ninth is told to wait");
    const ULONGLONG started = GetTickCount64();
    Require(client.session.Finish(std::chrono::seconds(2)) && GetTickCount64() - started < 1'000,
            "the client goes, and everything ends");
}

void TestProgress() {
    Machine machine;
    Client client(machine);
    std::string line =
        Modern("1", "tools/call", "\"name\":\"gtg_measure\",\"arguments\":{\"seconds\":3},");
    const std::string meta = "\"_meta\":{";
    line.insert(line.find(meta) + meta.size(), "\"progressToken\":\"tok\",");
    client.Say(line);
    (void)client.Answer("1");
    const auto all = client.All();
    double last = 0.0;
    int told = 0;
    for (const json::Value& message : all) {
        const json::Value* method = message.Find("method");
        if (method == nullptr) continue;
        Require(method->text == "notifications/progress", "nothing else is sent unasked");
        Require(At(At(message, "params"), "progressToken").text == "tok", "for this call");
        ++told;
        last += 1.0;
    }
    Require(told == 2, "after the first and the second second");
    Require(all.back().Find("id") != nullptr, "and none after the answer");
}

}  // namespace

int main(const int argc, char** argv) {
    const std::vector<std::pair<std::string, std::function<void()>>> tests{
        {"AllowsNothingUntilTicked", TestAllowsNothingUntilTicked},
        {"PreferenceRoundTrip", TestPreferenceRoundTrip},
        {"PreferenceNeedsARange", TestPreferenceNeedsARange},
        {"PreferenceThatCannotBeSaved", TestPreferenceThatCannotBeSaved},
        {"Measurement", TestMeasurement},
        {"MeasurementWithoutACounter", TestMeasurementWithoutACounter},
        {"StatusWhileGtgIsClosed", TestStatusWhileGtgIsClosed},
        {"WhereGtgCannotBeSeen", TestWhereGtgCannotBeSeen},
        {"StatusWithoutACard", TestStatusWithoutACard},
        {"OthersWhileGtgIsClosed", TestOthersWhileGtgIsClosed},
        {"Releases", TestReleases},
        {"VersionsAreTold", TestVersionsAreTold},
        {"AnOlderGtg", TestAnOlderGtg},
        {"ReadingWaitsForAnUpdate", TestReadingWaitsForAnUpdate},
        {"AnElevatedUpdateIsSeen", TestAnElevatedUpdateIsSeen},
        {"MeasureTool", TestMeasureTool},
        {"Arguments", TestArguments},
        {"Definitions", TestDefinitions},
        {"DriverLog", TestDriverLog},
        {"ModernClient", TestModernClient},
        {"ModernVersions", TestModernVersions},
        {"OlderClient", TestOlderClient},
        {"WrongMessages", TestWrongMessages},
        {"LongCalls", TestLongCalls},
        {"Progress", TestProgress},
    };
    const std::string only = argc == 2 ? argv[1] : "";
    int failures = 0;
    int run = 0;
    for (const auto& [name, test] : tests) {
        if (!only.empty() && name != only) continue;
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
