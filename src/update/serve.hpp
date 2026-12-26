#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "update/digest.hpp"
#include "update/host_address.hpp"
#include "update/manifest.hpp"

// Serving the build this GTG runs to other GTGs on the local network that name
// it as their update source (http://<address>:<port>), for the addresses on its
// allow list only.
//
// It serves these and nothing else: a gtg-update.json written from the
// install's own files, GpuThermalGuard.exe, and gtg_overlay.dll and gtg-mcp.exe
// when the install has them.
// The receiver believes only the hashes and installs only what the pinned
// certificate signed, so the server needs no secret and the network no
// encryption; the allow list limits who can make this machine do the work.
//
// One connection at a time, on a Tray-owned thread in background mode that
// exists only while serving is on. Nothing here touches NVML, protection, the
// peer link, the Service or IPC, and Winsock is loaded from System32 only while
// it runs, so the executable's import table does not change.
namespace gtg::update {

inline constexpr char kExecutableName[] = "GpuThermalGuard.exe";
inline constexpr char kOverlayName[] = "gtg_overlay.dll";
inline constexpr char kAgentName[] = "gtg-mcp.exe";

struct ServedFile {
    std::string name;
    std::filesystem::path path;
    std::uint64_t size{};
    Digest sha256{};
};

struct ServedBuild {
    Version version;
    // The executable's link time. A receiver on the same version compares it
    // with its own link time, as it compares a publish time, so a build is
    // newer only when it was linked later.
    std::int64_t linked_unix_ms{};
    ServedFile executable;
    std::optional<ServedFile> overlay;
    // The program agents start.
    std::optional<ServedFile> agent;
};

// ISO-8601 UTC with milliseconds: YYYY-MM-DDTHH:MM:SS.mmmZ.
[[nodiscard]] std::string FormatUtcMs(std::int64_t unix_ms);

// The manifest a served build is read with, in the format the publish script
// writes: "overlay" (the executable and the DLL) when the install has the DLL,
// and "no-overlay" (without the DLL) always, as a release has it. gtg-mcp.exe is
// in both when the install has it.
[[nodiscard]] std::optional<std::string> ServedManifest(const ServedBuild& build,
                                                        const Sha256& sha);

// The running executable (served as GpuThermalGuard.exe, whatever its file is
// called) and the gtg_overlay.dll and gtg-mcp.exe beside it, each read once (at
// most kMaxFileBytes) and hashed.
[[nodiscard]] std::optional<ServedBuild> ReadServedBuild(const std::filesystem::path& executable,
                                                         const Version& version,
                                                         std::int64_t linked_unix_ms,
                                                         const Sha256& sha, std::wstring& problem);

enum class ServedItem {
    Manifest,
    Executable,
    Overlay,
    Agent,
};

struct ServeRequest {
    enum class Status {
        // No empty line yet.
        Incomplete,
        Ok,
        BadRequest,
        MethodNotAllowed,
        NotFound,
        // No empty line within kMaxRequestBytes.
        TooLarge,
    };

    Status status{Status::Incomplete};
    ServedItem item{ServedItem::Manifest};
};

inline constexpr std::size_t kMaxRequestBytes = 4096;

// What has been received so far: "GET <path> HTTP/1.1" (or 1.0), headers and
// an empty line, all within kMaxRequestBytes. The headers are not read. The
// paths are exact: /gtg-update.json, /GpuThermalGuard.exe and, when the build
// has them, /gtg_overlay.dll and /gtg-mcp.exe.
[[nodiscard]] ServeRequest ParseServeRequest(std::string_view received, bool has_overlay,
                                             bool has_agent) noexcept;

// The status line and headers of a response that closes its connection.
[[nodiscard]] std::string ResponseHead(int status, std::uint64_t length, std::string_view type);

// The request must arrive within this; a connection, however slow, ends after
// the receiver's own deadline; one that takes nothing for kStallMs is let go
// so the next machine is not kept waiting.
inline constexpr std::uint64_t kRequestMs = 5'000;
inline constexpr std::uint64_t kConnectionMs = 10 * 60'000;
inline constexpr std::uint64_t kStallMs = 30'000;
// How long Stop waits for the thread. It looks at its stop flag at least every
// 250 ms; a thread still inside a read of a stalled disk is detached with the
// state it shares.
inline constexpr std::uint32_t kServerStopWaitMs = 2'000;

class UpdateServer {
public:
    struct Config {
        // 0 takes any free port (tests).
        std::uint16_t port{kServePort};
        std::vector<Ipv4Range> allow;
        // The running executable.
        std::filesystem::path executable;
        Version version;
        std::int64_t linked_unix_ms{};
        // Listen on 127.0.0.1 only (tests).
        bool loopback_only{};
    };

    struct Status {
        enum class State {
            Off,
            Starting,
            Serving,
            Failed,
        };

        State state{State::Off};
        // The port listened on, once serving.
        std::uint16_t port{};
        // Why it failed, for the reader and the journal.
        std::wstring problem;
        // Requests answered with a file or the manifest.
        std::uint64_t served{};
    };

    UpdateServer() = default;

    ~UpdateServer() { Stop(); }

    UpdateServer(const UpdateServer&) = delete;
    UpdateServer& operator=(const UpdateServer&) = delete;

    // Starts the thread and returns at once; a server already running is
    // stopped first.
    void Start(Config config);
    // At most kServerStopWaitMs.
    void Stop() noexcept;
    [[nodiscard]] Status Read() const;

    // Defined with the thread.
    struct Shared;

private:
    std::shared_ptr<Shared> shared_;
    std::thread thread_;
};

}  // namespace gtg::update
