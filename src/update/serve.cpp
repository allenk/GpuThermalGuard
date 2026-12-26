#include "update/serve.hpp"

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <utility>

#include "localization/localization.hpp"
#include "logging/logger.hpp"
#include "update/json.hpp"
#include "update/source.hpp"

namespace gtg::update {
namespace {

template <typename T>
T Resolve(const HMODULE module, const char* name) noexcept {
    return module == nullptr ? nullptr : reinterpret_cast<T>(GetProcAddress(module, name));
}

// Winsock, from System32 while serving: nothing here may call a Winsock
// function directly, or the executable would import ws2_32.dll. That includes
// htons and FD_ISSET, hence the byte swaps and the fd_count checks below.
struct Winsock {
    HMODULE module{};
    decltype(&WSAStartup) startup{};
    decltype(&WSACleanup) cleanup{};
    decltype(&::socket) open{};
    decltype(&::bind) bind{};
    decltype(&::listen) listen{};
    decltype(&::accept) accept{};
    decltype(&::select) select{};
    decltype(&::recv) receive{};
    decltype(&::send) send{};
    decltype(&::shutdown) shutdown{};
    decltype(&::closesocket) close{};
    decltype(&::setsockopt) set_option{};
    decltype(&::ioctlsocket) control{};
    decltype(&::getsockname) local_name{};
    decltype(&WSAGetLastError) last_error{};

    bool Load() noexcept {
        module = LoadLibraryExW(L"ws2_32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        startup = Resolve<decltype(startup)>(module, "WSAStartup");
        cleanup = Resolve<decltype(cleanup)>(module, "WSACleanup");
        open = Resolve<decltype(open)>(module, "socket");
        bind = Resolve<decltype(bind)>(module, "bind");
        listen = Resolve<decltype(listen)>(module, "listen");
        accept = Resolve<decltype(accept)>(module, "accept");
        select = Resolve<decltype(select)>(module, "select");
        receive = Resolve<decltype(receive)>(module, "recv");
        send = Resolve<decltype(send)>(module, "send");
        shutdown = Resolve<decltype(shutdown)>(module, "shutdown");
        close = Resolve<decltype(close)>(module, "closesocket");
        set_option = Resolve<decltype(set_option)>(module, "setsockopt");
        control = Resolve<decltype(control)>(module, "ioctlsocket");
        local_name = Resolve<decltype(local_name)>(module, "getsockname");
        last_error = Resolve<decltype(last_error)>(module, "WSAGetLastError");
        return startup && cleanup && open && bind && listen && accept && select && receive &&
               send && shutdown && close && set_option && control && local_name && last_error;
    }

    void Unload() noexcept {
        if (module != nullptr) FreeLibrary(module);
        module = nullptr;
    }
};

// Validated ASCII: versions, hex digits, paths, the reasons below.
std::wstring Wide(const std::string_view ascii) {
    return std::wstring(ascii.begin(), ascii.end());
}

std::uint16_t Swap16(const std::uint16_t value) noexcept {
    return static_cast<std::uint16_t>((value >> 8) | (value << 8));
}

std::uint32_t Swap32(const std::uint32_t value) noexcept {
    return (value >> 24) | ((value >> 8) & 0xFF00u) | ((value << 8) & 0xFF0000u) | (value << 24);
}

std::string_view ReasonOf(const int status) noexcept {
    switch (status) {
        case 200:
            return "OK";
        case 400:
            return "Bad Request";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 431:
            return "Request Header Fields Too Large";
        case 503:
            return "Service Unavailable";
        default:
            return "Error";
    }
}

std::optional<ServedFile> ReadServedFile(const std::filesystem::path& path, const char* name,
                                         const Sha256& sha, std::wstring& problem) {
    const ReadResult read = ReadBounded(path, kMaxFileBytes);
    if (read.status != ReadResult::Status::Ok) {
        problem =
            read.status == ReadResult::Status::TooLarge
                ? localization::Format(L"{} 太大，無法提供", L"{} is too large to serve",
                                       path.filename().wstring())
                : localization::Format(L"無法讀取 {}（Win32 {}）", L"{} cannot be read (Win32 {})",
                                       path.filename().wstring(), read.error);
        return std::nullopt;
    }
    const auto digest = sha.Of(read.bytes);
    if (!digest) {
        problem = localization::Select(L"無法計算 SHA-256", L"SHA-256 is unavailable");
        return std::nullopt;
    }
    ServedFile file;
    file.name = name;
    file.path = path;
    file.size = read.bytes.size();
    file.sha256 = *digest;
    return file;
}

std::string FileJson(const ServedFile& file) {
    return std::format("{{\"name\":{},\"size\":{},\"sha256\":\"{}\"}}", json::Quote(file.name),
                       file.size, ToHex(file.sha256));
}

}  // namespace

std::string FormatUtcMs(const std::int64_t unix_ms) {
    using namespace std::chrono;
    const sys_time<milliseconds> time{milliseconds{unix_ms}};
    const sys_days day = floor<days>(time);
    const year_month_day date{day};
    const hh_mm_ss<milliseconds> clock{time - day};
    return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z", static_cast<int>(date.year()),
                       static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()),
                       clock.hours().count(), clock.minutes().count(), clock.seconds().count(),
                       clock.subseconds().count());
}

std::optional<std::string> ServedManifest(const ServedBuild& build, const Sha256& sha) {
    std::vector<ManifestVariant> variants;
    ManifestVariant no_overlay;
    no_overlay.name = "no-overlay";
    no_overlay.build = build.executable.sha256;
    variants.push_back(no_overlay);
    if (build.overlay) {
        ManifestVariant overlay;
        overlay.name = "overlay";
        overlay.build = build.executable.sha256;
        variants.push_back(overlay);
    }
    const auto release = ReleaseOf(variants, sha);
    if (!release) return std::nullopt;
    std::string text = std::format(
        "{{\"format\":1,\"version\":\"{}\",\"release\":\"{}\",\"published\":\"{}\","
        "\"notes\":\"\",\"entry\":{},\"variants\":{{",
        FormatVersion(build.version), ToHex(*release), FormatUtcMs(build.linked_unix_ms),
        json::Quote(kExecutableName));
    const std::string agent = build.agent ? "," + FileJson(*build.agent) : std::string();
    text += std::format("\"no-overlay\":{{\"build\":\"{}\",\"files\":[{}{}]}}",
                        ToHex(build.executable.sha256), FileJson(build.executable), agent);
    if (build.overlay) {
        text += std::format(",\"overlay\":{{\"build\":\"{}\",\"files\":[{},{}{}]}}",
                            ToHex(build.executable.sha256), FileJson(build.executable),
                            FileJson(*build.overlay), agent);
    }
    text += "}}";
    return text;
}

std::optional<ServedBuild> ReadServedBuild(const std::filesystem::path& executable,
                                           const Version& version,
                                           const std::int64_t linked_unix_ms, const Sha256& sha,
                                           std::wstring& problem) {
    ServedBuild build;
    build.version = version;
    build.linked_unix_ms = linked_unix_ms;
    auto entry = ReadServedFile(executable, kExecutableName, sha, problem);
    if (!entry) return std::nullopt;
    build.executable = std::move(*entry);
    const auto beside = [&](const char* name, std::optional<ServedFile>& served) {
        std::error_code error;
        const std::filesystem::path path = executable.parent_path() / name;
        if (!std::filesystem::exists(path, error)) return true;
        served = ReadServedFile(path, name, sha, problem);
        return served.has_value();
    };
    if (!beside(kOverlayName, build.overlay) || !beside(kAgentName, build.agent)) {
        return std::nullopt;
    }
    return build;
}

ServeRequest ParseServeRequest(const std::string_view received, const bool has_overlay,
                               const bool has_agent) noexcept {
    ServeRequest request;
    const std::size_t end = received.find("\r\n\r\n");
    if (end == std::string_view::npos || end + 4 > kMaxRequestBytes) {
        request.status = received.size() >= kMaxRequestBytes ? ServeRequest::Status::TooLarge
                                                             : ServeRequest::Status::Incomplete;
        return request;
    }
    const std::string_view line = received.substr(0, received.find("\r\n"));
    const std::size_t first = line.find(' ');
    const std::size_t second = first == std::string_view::npos ? first : line.find(' ', first + 1);
    if (first == 0 || second == std::string_view::npos ||
        line.find(' ', second + 1) != std::string_view::npos) {
        request.status = ServeRequest::Status::BadRequest;
        return request;
    }
    const std::string_view method = line.substr(0, first);
    const std::string_view target = line.substr(first + 1, second - first - 1);
    const std::string_view version = line.substr(second + 1);
    if (version != "HTTP/1.1" && version != "HTTP/1.0") {
        request.status = ServeRequest::Status::BadRequest;
        return request;
    }
    if (method != "GET") {
        request.status = ServeRequest::Status::MethodNotAllowed;
        return request;
    }
    request.status = ServeRequest::Status::Ok;
    if (target == "/gtg-update.json") {
        request.item = ServedItem::Manifest;
    } else if (target == "/GpuThermalGuard.exe") {
        request.item = ServedItem::Executable;
    } else if (target == "/gtg_overlay.dll" && has_overlay) {
        request.item = ServedItem::Overlay;
    } else if (target == "/gtg-mcp.exe" && has_agent) {
        request.item = ServedItem::Agent;
    } else {
        request.status = ServeRequest::Status::NotFound;
    }
    return request;
}

std::string ResponseHead(const int status, const std::uint64_t length,
                         const std::string_view type) {
    std::string head = std::format("HTTP/1.1 {} {}\r\n", status, ReasonOf(status));
    if (!type.empty()) head += std::format("Content-Type: {}\r\n", type);
    if (status == 405) head += "Allow: GET\r\n";
    head += std::format(
        "Content-Length: {}\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", length);
    return head;
}

struct UpdateServer::Shared {
    std::atomic<bool> stop{false};
    mutable std::mutex mutex;
    Status status;

    void Publish(const Status& next) {
        std::scoped_lock lock(mutex);
        status = next;
    }
};

namespace {

using Shared = UpdateServer::Shared;
using Status = UpdateServer::Status;

// One served connection. Sockets are non-blocking and every wait is at most
// 250 ms, so the stop flag is seen within that.
class Connection {
public:
    Connection(const Winsock& ws, const SOCKET socket, const Shared& shared) noexcept
        : ws_(ws),
          socket_(socket),
          shared_(shared),
          started_(GetTickCount64()),
          progress_(started_) {}

    ~Connection() {
        (void)ws_.shutdown(socket_, SD_SEND);
        // What the other side still sends is read, briefly: closing with
        // unread bytes resets the connection, and a reset can discard the
        // response before the reader has it.
        char scratch[1024];
        std::size_t drained = 0;
        const std::uint64_t until = GetTickCount64() + 1'000;
        while (GetTickCount64() < until && drained < 65'536 && !shared_.stop.load()) {
            if (!Wait(false)) continue;
            const int got = ws_.receive(socket_, scratch, sizeof(scratch), 0);
            if (got < 0 && ws_.last_error() == WSAEWOULDBLOCK) continue;
            if (got <= 0) break;
            drained += static_cast<std::size_t>(got);
        }
        (void)ws_.close(socket_);
    }

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // The request, or why there is none.
    [[nodiscard]] ServeRequest Receive(const ServedBuild& build, std::string& why) {
        std::string received;
        char buffer[1024];
        for (;;) {
            if (shared_.stop.load()) {
                why = "stopped";
                return {};
            }
            if (GetTickCount64() - started_ > kRequestMs) {
                why = "no request in time";
                return {};
            }
            if (!Wait(false)) continue;
            const int got = ws_.receive(socket_, buffer, sizeof(buffer), 0);
            if (got == 0) {
                why = "closed";
                return {};
            }
            if (got < 0) {
                if (ws_.last_error() == WSAEWOULDBLOCK) continue;
                why = std::format("receive error {}", ws_.last_error());
                return {};
            }
            received.append(buffer, static_cast<std::size_t>(got));
            const ServeRequest request =
                ParseServeRequest(received, build.overlay.has_value(), build.agent.has_value());
            if (request.status != ServeRequest::Status::Incomplete) return request;
        }
    }

    [[nodiscard]] bool Send(const char* data, const std::size_t size, std::string& why) {
        std::size_t sent = 0;
        while (sent < size) {
            const std::uint64_t now = GetTickCount64();
            if (shared_.stop.load()) {
                why = "stopped";
                return false;
            }
            if (now - started_ > kConnectionMs) {
                why = "connection deadline";
                return false;
            }
            if (now - progress_ > kStallMs) {
                why = "the receiver stopped reading";
                return false;
            }
            if (!Wait(true)) continue;
            const int chunk = static_cast<int>(std::min<std::size_t>(size - sent, 1 << 16));
            const int done = ws_.send(socket_, data + sent, chunk, 0);
            if (done > 0) {
                sent += static_cast<std::size_t>(done);
                progress_ = GetTickCount64();
            } else if (ws_.last_error() != WSAEWOULDBLOCK) {
                why = std::format("send error {}", ws_.last_error());
                return false;
            }
        }
        return true;
    }

private:
    // Whether the socket is ready, after at most 250 ms.
    [[nodiscard]] bool Wait(const bool write) const noexcept {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(socket_, &set);
        timeval timeout{0, 250'000};
        const int ready =
            ws_.select(0, write ? nullptr : &set, write ? &set : nullptr, nullptr, &timeout);
        return ready > 0 && set.fd_count == 1;
    }

    const Winsock& ws_;
    SOCKET socket_;
    const Shared& shared_;
    std::uint64_t started_;
    std::uint64_t progress_;
};

class File {
public:
    explicit File(const HANDLE handle) noexcept : handle_(handle) {}

    ~File() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }

    File(const File&) = delete;
    File& operator=(const File&) = delete;

    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }

    [[nodiscard]] bool Valid() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_;
};

std::string_view PathOf(const ServedItem item) noexcept {
    switch (item) {
        case ServedItem::Manifest:
            return "/gtg-update.json";
        case ServedItem::Executable:
            return "/GpuThermalGuard.exe";
        case ServedItem::Overlay:
            return "/gtg_overlay.dll";
        case ServedItem::Agent:
            return "/gtg-mcp.exe";
    }
    return "?";
}

// Streams a served file as the manifest lists it. A file that no longer has
// the listed size is not sent at all; one changed in place would fail the
// receiver's hash check, which is where that is caught.
int SendFile(Connection& connection, const ServedFile& file, std::uint64_t& bytes,
             std::string& why) {
    File handle(CreateFileW(file.path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    LARGE_INTEGER size{};
    if (!handle.Valid() || !GetFileSizeEx(handle.Get(), &size) ||
        static_cast<std::uint64_t>(size.QuadPart) != file.size) {
        why = "the file changed since serving started";
        const std::string head = ResponseHead(503, 0, {});
        (void)connection.Send(head.data(), head.size(), why);
        return 503;
    }
    const std::string head = ResponseHead(200, file.size, "application/octet-stream");
    if (!connection.Send(head.data(), head.size(), why)) return 200;
    std::vector<char> buffer(1 << 16);
    while (bytes < file.size) {
        DWORD read = 0;
        const DWORD chunk =
            static_cast<DWORD>(std::min<std::uint64_t>(file.size - bytes, buffer.size()));
        if (!ReadFile(handle.Get(), buffer.data(), chunk, &read, nullptr) || read == 0) {
            why = std::format("read error {}", GetLastError());
            return 200;
        }
        if (!connection.Send(buffer.data(), read, why)) return 200;
        bytes += read;
    }
    return 200;
}

void Run(const std::shared_ptr<Shared> shared, const UpdateServer::Config config) {
    (void)SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    Status status;
    status.state = Status::State::Starting;
    const auto fail = [&](std::wstring problem) {
        status.state = Status::State::Failed;
        status.problem = std::move(problem);
        (void)logging::TryWarning(L"update server: not serving: " + status.problem);
        shared->Publish(status);
    };
    const Sha256 sha;
    std::wstring problem;
    const auto build =
        ReadServedBuild(config.executable, config.version, config.linked_unix_ms, sha, problem);
    const auto manifest = build ? ServedManifest(*build, sha) : std::nullopt;
    if (!build || !manifest) {
        fail(problem.empty() ? std::wstring(localization::Select(L"無法寫出清單",
                                                                 L"The manifest cannot be written"))
                             : problem);
        return;
    }
    if (shared->stop.load()) {
        shared->Publish({});
        return;
    }
    Winsock ws;
    WSADATA data{};
    if (!ws.Load() || ws.startup(MAKEWORD(2, 2), &data) != 0) {
        ws.Unload();
        fail(std::wstring(localization::Select(L"無法載入 Winsock", L"Winsock cannot be loaded")));
        return;
    }
    const SOCKET listener = ws.open(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = Swap16(config.port);
    address.sin_addr.s_addr = config.loopback_only ? Swap32(INADDR_LOOPBACK) : INADDR_ANY;
    BOOL exclusive = TRUE;
    u_long nonblocking = 1;
    int length = sizeof(address);
    const bool listening =
        listener != INVALID_SOCKET &&
        ws.set_option(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                      reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == 0 &&
        ws.bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
        ws.listen(listener, 4) == 0 && ws.control(listener, FIONBIO, &nonblocking) == 0 &&
        ws.local_name(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0;
    if (!listening) {
        const int error = ws.last_error();
        if (listener != INVALID_SOCKET) (void)ws.close(listener);
        (void)ws.cleanup();
        ws.Unload();
        fail(error == WSAEADDRINUSE
                 ? localization::Format(L"TCP {} 已被其他程式使用",
                                        L"TCP {} is in use by another program", config.port)
                 : localization::Format(L"無法在 TCP {} 上提供（Winsock {}）",
                                        L"Cannot serve on TCP {} (Winsock {})", config.port,
                                        error));
        return;
    }
    status.state = Status::State::Serving;
    status.port = Swap16(address.sin_port);
    shared->Publish(status);
    (void)logging::TryInfo(std::format(L"update server: serving {} build {} ({}) on TCP {} to {}",
                                       Wide(FormatVersion(config.version)),
                                       Wide(ToHex(build->executable.sha256).substr(0, 8)),
                                       build->overlay ? L"overlay, no-overlay" : L"no-overlay",
                                       status.port, FormatAllowList(config.allow)));

    std::uint64_t last_refusal_ms = 0;
    std::uint64_t refusals = 0;
    while (!shared->stop.load()) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(listener, &set);
        timeval timeout{0, 250'000};
        if (ws.select(0, &set, nullptr, nullptr, &timeout) <= 0 || set.fd_count != 1) continue;
        sockaddr_in peer{};
        int peer_length = sizeof(peer);
        const SOCKET client = ws.accept(listener, reinterpret_cast<sockaddr*>(&peer), &peer_length);
        if (client == INVALID_SOCKET) continue;
        const Ipv4 from = Swap32(peer.sin_addr.s_addr);
        if (!Allows(config.allow, from)) {
            // Closed before a byte is read. One journal line per 10 s at most,
            // so a scan cannot fill the journal.
            (void)ws.close(client);
            ++refusals;
            const std::uint64_t now = GetTickCount64();
            if (last_refusal_ms == 0 || now - last_refusal_ms >= 10'000) {
                (void)logging::TryInfo(std::format(
                    L"update server: refused {} (not on the allow list); refusals since the last "
                    L"line: {}",
                    FormatIpv4(from), refusals));
                last_refusal_ms = now;
                refusals = 0;
            }
            continue;
        }
        (void)ws.control(client, FIONBIO, &nonblocking);
        Connection connection(ws, client, *shared);
        std::string why;
        const ServeRequest request = connection.Receive(*build, why);
        int code = 0;
        std::uint64_t bytes = 0;
        switch (request.status) {
            case ServeRequest::Status::Incomplete:
                break;
            case ServeRequest::Status::Ok:
                if (request.item == ServedItem::Manifest) {
                    const std::string head =
                        ResponseHead(200, manifest->size(), "application/json");
                    code = 200;
                    if (connection.Send(head.data(), head.size(), why) &&
                        connection.Send(manifest->data(), manifest->size(), why)) {
                        bytes = manifest->size();
                    }
                } else {
                    const ServedFile& file = request.item == ServedItem::Overlay ? *build->overlay
                                             : request.item == ServedItem::Agent
                                                 ? *build->agent
                                                 : build->executable;
                    code = SendFile(connection, file, bytes, why);
                }
                break;
            default: {
                code = request.status == ServeRequest::Status::NotFound           ? 404
                       : request.status == ServeRequest::Status::MethodNotAllowed ? 405
                       : request.status == ServeRequest::Status::TooLarge         ? 431
                                                                                  : 400;
                const std::string head = ResponseHead(code, 0, {});
                (void)connection.Send(head.data(), head.size(), why);
                break;
            }
        }
        const bool complete = code == 200 && why.empty();
        if (complete) {
            status.served += 1;
            shared->Publish(status);
        }
        (void)logging::TryInfo(
            std::format(L"update server: {} {} {} bytes={}{}", FormatIpv4(from),
                        request.status == ServeRequest::Status::Ok ? Wide(PathOf(request.item))
                                                                   : std::wstring(L"-"),
                        code, bytes, why.empty() ? std::wstring() : L" (" + Wide(why) + L")"));
    }
    (void)ws.close(listener);
    (void)ws.cleanup();
    ws.Unload();
    (void)logging::TryInfo(L"update server: stopped");
    shared->Publish({});
}

}  // namespace

void UpdateServer::Start(Config config) {
    Stop();
    shared_ = std::make_shared<Shared>();
    Status starting;
    starting.state = Status::State::Starting;
    shared_->Publish(starting);
    try {
        thread_ = std::thread(Run, shared_, std::move(config));
    } catch (...) {
        Status failed;
        failed.state = Status::State::Failed;
        failed.problem =
            localization::Select(L"無法啟動提供的執行緒", L"The serving thread cannot be started");
        shared_->Publish(failed);
    }
}

void UpdateServer::Stop() noexcept {
    if (shared_) shared_->stop.store(true);
    if (thread_.joinable()) {
        if (WaitForSingleObject(thread_.native_handle(), kServerStopWaitMs) == WAIT_OBJECT_0) {
            thread_.join();
        } else {
            thread_.detach();
        }
    }
    shared_.reset();
}

UpdateServer::Status UpdateServer::Read() const {
    if (!shared_) return {};
    std::scoped_lock lock(shared_->mutex);
    return shared_->status;
}

}  // namespace gtg::update
