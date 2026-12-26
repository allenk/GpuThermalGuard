#include "agent/server.hpp"

#include <windows.h>

#include <sddl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "logging/logger.hpp"

namespace gtg::agent {
namespace {

class Handle {
public:
    Handle() = default;

    explicit Handle(const HANDLE handle) noexcept
        : handle_(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}

    ~Handle() {
        if (handle_ != nullptr) CloseHandle(handle_);
    }

    Handle(Handle&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}

    Handle& operator=(Handle&& other) noexcept {
        std::swap(handle_, other.handle_);
        return *this;
    }

    [[nodiscard]] HANDLE get() const noexcept { return handle_; }

    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    HANDLE handle_{nullptr};
};

Caller WhoAsks(const HANDLE pipe) {
    Caller caller;
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid) || pid == 0) return caller;
    caller.pid = pid;
    const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) return caller;
    std::array<wchar_t, 1024> path{};
    DWORD length = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process.get(), 0, path.data(), &length)) return caller;
    const std::wstring_view whole(path.data(), length);
    const auto slash = whole.find_last_of(L'\\');
    caller.image = slash == std::wstring_view::npos ? whole : whole.substr(slash + 1);
    return caller;
}

enum class Stage {
    Listening,  // for a client
    Reading,    // its request
    Waiting,    // for the UI's answer; no I/O in progress
    Writing,    // the answer
    Closing,    // until the client has read it and closed, or its time is up
    Broken,     // could not listen again
};

// One place on the pipe. Never moved while I/O is in progress.
struct Place {
    Handle pipe;
    Handle event;
    OVERLAPPED overlapped{};
    Stage stage{Stage::Broken};
    // The kernel took the last operation, so the OVERLAPPED holds its result or
    // will. After one that failed at once it says "pending" for ever, and
    // nothing may wait for it.
    bool started{};
    ULONGLONG deadline{};
    std::uint64_t ask{};
    // One byte more than a request, so that a longer message is seen as one.
    std::array<std::byte, sizeof(Request) + 1> in{};
    std::vector<std::byte> out;

    [[nodiscard]] bool Busy() const noexcept {
        return stage != Stage::Waiting && stage != Stage::Broken;
    }
};

}  // namespace

struct Server::Shared {
    Options options;
    Handle stop;
    Handle wake;  // an answer is there
    std::vector<std::unique_ptr<Place>> places;
    std::atomic<bool> ended{};

    std::mutex mutex;
    std::uint64_t next_id{1};
    std::deque<Ask> asks;
    std::vector<std::pair<std::uint64_t, Answer>> answers;

    void Run() noexcept;

private:
    void Listen(Place& place) noexcept;
    void Read(Place& place) noexcept;
    void Asked(Place& place, DWORD bytes);
    void Write(Place& place, Result result, std::string_view json);
    void Close(Place& place) noexcept;
    void ReadPast(Place& place) noexcept;
    void Cancel(Place& place) noexcept;
    void Recycle(Place& place) noexcept;
    void Finished(Place& place);
    void Expired(Place& place);
    void Deliver();
    void Forget(std::uint64_t id) noexcept;
};

std::wstring PipeSecurity(const std::wstring& user_sid, const bool administrators_own,
                          const int instances) {
    // Read and write without FILE_CREATE_PIPE_INSTANCE. With it, any program
    // of this user could add an instance of its own and answer some of the
    // clients in GTG's place.
    constexpr DWORD kConnect =
        (FILE_GENERIC_READ | FILE_GENERIC_WRITE) & ~static_cast<DWORD>(FILE_CREATE_PIPE_INSTANCE);
    if (administrators_own) {
        return std::format(L"O:BAD:P(A;;{:#x};;;{})(A;;GA;;;BA)(A;;GA;;;SY)", kConnect, user_sid);
    }
    const DWORD user = instances > 1 ? kConnect | FILE_CREATE_PIPE_INSTANCE : kConnect;
    return std::format(L"O:{}D:P(A;;{:#x};;;{})(A;;GA;;;SY)", user_sid, user, user_sid);
}

std::wstring CurrentUserSid() {
    HANDLE raw = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) return {};
    const Handle token(raw);
    alignas(TOKEN_USER) std::array<std::byte, 256> buffer{};
    DWORD size = 0;
    if (!GetTokenInformation(token.get(), TokenUser, buffer.data(),
                             static_cast<DWORD>(buffer.size()), &size)) {
        return {};
    }
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER*>(buffer.data())->User.Sid,
                                &text)) {
        return {};
    }
    std::wstring sid(text);
    LocalFree(text);
    return sid;
}

bool Server::Start(Options options, unsigned long& error) {
    Stop();
    error = ERROR_SUCCESS;
    auto shared = std::make_shared<Shared>();
    shared->options = std::move(options);
    shared->stop = Handle(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    shared->wake = Handle(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!shared->stop || !shared->wake) {
        error = GetLastError();
        return false;
    }

    const std::wstring sid = CurrentUserSid();
    if (sid.empty()) {
        error = ERROR_NO_SUCH_USER;
        return false;
    }
    const std::wstring sddl =
        PipeSecurity(sid, shared->options.administrators_own, shared->options.instances);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                              &descriptor, nullptr)) {
        error = GetLastError();
        return false;
    }

    // Every instance now, so that a name somebody else holds is known here and
    // not on a thread later.
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
    for (int i = 0; i < shared->options.instances && error == ERROR_SUCCESS; ++i) {
        auto place = std::make_unique<Place>();
        const DWORD first = i == 0 ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0;
        place->pipe = Handle(CreateNamedPipeW(
            shared->options.pipe.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | first,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            static_cast<DWORD>(shared->options.instances),
            static_cast<DWORD>(sizeof(ReplyHeader) + kMaxReplyBytes),
            static_cast<DWORD>(sizeof(Request)), 0, &attributes));
        if (!place->pipe) error = GetLastError();
        place->event = Handle(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (error == ERROR_SUCCESS && !place->event) error = GetLastError();
        shared->places.push_back(std::move(place));
    }
    LocalFree(descriptor);
    if (error != ERROR_SUCCESS) return false;

    try {
        thread_ = std::thread([shared] { shared->Run(); });
    } catch (...) {
        error = ERROR_NOT_ENOUGH_MEMORY;
        return false;
    }
    shared_ = std::move(shared);
    return true;
}

void Server::Stop() noexcept {
    if (shared_ != nullptr) SetEvent(shared_->stop.get());
    if (thread_.joinable()) thread_.join();
    shared_.reset();
}

bool Server::Running() const noexcept {
    return shared_ != nullptr && !shared_->ended.load();
}

std::optional<Ask> Server::Take() {
    if (shared_ == nullptr) return std::nullopt;
    std::scoped_lock lock(shared_->mutex);
    if (shared_->asks.empty()) return std::nullopt;
    Ask ask = std::move(shared_->asks.front());
    shared_->asks.pop_front();
    return ask;
}

void Server::Reply(const std::uint64_t id, Answer answer) {
    if (shared_ == nullptr) return;
    {
        std::scoped_lock lock(shared_->mutex);
        shared_->answers.emplace_back(id, std::move(answer));
    }
    SetEvent(shared_->wake.get());
}

void Server::Shared::Listen(Place& place) noexcept {
    // A client that came and went in between leaves ERROR_NO_DATA behind.
    for (int attempt = 0; attempt < 8; ++attempt) {
        place.overlapped = {};
        place.overlapped.hEvent = place.event.get();
        ResetEvent(place.event.get());
        place.started = false;
        place.stage = Stage::Listening;
        if (ConnectNamedPipe(place.pipe.get(), &place.overlapped)) {
            place.started = true;
            return;
        }
        switch (GetLastError()) {
            case ERROR_IO_PENDING:
                place.started = true;
                return;
            case ERROR_PIPE_CONNECTED:
                // Somebody connected before the place began to listen.
                SetEvent(place.event.get());
                return;
            case ERROR_NO_DATA:
                DisconnectNamedPipe(place.pipe.get());
                continue;
            default:
                break;
        }
        break;
    }
    place.stage = Stage::Broken;
    (void)logging::TryWarning(L"agent pipe: a place could not listen again");
}

void Server::Shared::Read(Place& place) noexcept {
    place.overlapped = {};
    place.overlapped.hEvent = place.event.get();
    ResetEvent(place.event.get());
    place.stage = Stage::Reading;
    place.deadline = GetTickCount64() + options.client_deadline_ms;
    // Finished at once, also with a message that is too long, the event is set.
    place.started = ReadFile(place.pipe.get(), place.in.data(), static_cast<DWORD>(place.in.size()),
                             nullptr, &place.overlapped) != FALSE ||
                    GetLastError() == ERROR_IO_PENDING || GetLastError() == ERROR_MORE_DATA;
    if (!place.started) Recycle(place);
}

void Server::Shared::Asked(Place& place, const DWORD bytes) {
    const ParsedRequest parsed = ParseRequest(std::span(place.in).first(bytes));
    if (!parsed.request) {
        Write(place, parsed.error, {});
        return;
    }
    const DWORD answer_ms = options.answer_deadline_ms != 0 ? options.answer_deadline_ms
                                                            : DeadlineMs(parsed.request->operation);
    Ask ask{0, *parsed.request, WhoAsks(place.pipe.get())};
    place.stage = Stage::Waiting;
    place.deadline = GetTickCount64() + answer_ms;

    std::scoped_lock lock(mutex);
    ask.id = next_id++;
    place.ask = ask.id;
    asks.push_back(std::move(ask));
}

void Server::Shared::Write(Place& place, Result result, std::string_view json) {
    if (json.size() > kMaxReplyBytes) {
        result = Result::Failed;
        json = {};
    }
    ReplyHeader header;
    header.result = result;
    header.length = static_cast<std::uint32_t>(json.size());
    place.out.resize(sizeof(header) + json.size());
    std::memcpy(place.out.data(), &header, sizeof(header));
    std::memcpy(place.out.data() + sizeof(header), json.data(), json.size());

    place.ask = 0;
    place.overlapped = {};
    place.overlapped.hEvent = place.event.get();
    ResetEvent(place.event.get());
    place.stage = Stage::Writing;
    place.deadline = GetTickCount64() + options.client_deadline_ms;
    place.started =
        WriteFile(place.pipe.get(), place.out.data(), static_cast<DWORD>(place.out.size()), nullptr,
                  &place.overlapped) != FALSE ||
        GetLastError() == ERROR_IO_PENDING;
    if (!place.started) Recycle(place);
}

// Disconnecting throws away what the client has not read yet, and flushing
// would wait for it without a limit. A read that ends when the client closes
// waits for the same thing on the event.
void Server::Shared::Close(Place& place) noexcept {
    place.stage = Stage::Closing;
    place.deadline = GetTickCount64() + options.client_deadline_ms;
    ReadPast(place);
}

// Whatever the client still says is thrown away, until it closes or its time
// is up.
void Server::Shared::ReadPast(Place& place) noexcept {
    place.overlapped = {};
    place.overlapped.hEvent = place.event.get();
    ResetEvent(place.event.get());
    place.started = ReadFile(place.pipe.get(), place.in.data(), static_cast<DWORD>(place.in.size()),
                             nullptr, &place.overlapped) != FALSE ||
                    GetLastError() == ERROR_IO_PENDING || GetLastError() == ERROR_MORE_DATA;
    if (!place.started) Recycle(place);
}

// The buffers stay until the kernel is done with them.
void Server::Shared::Cancel(Place& place) noexcept {
    if (!std::exchange(place.started, false)) return;
    DWORD ignored = 0;
    (void)CancelIoEx(place.pipe.get(), &place.overlapped);
    (void)GetOverlappedResult(place.pipe.get(), &place.overlapped, &ignored, TRUE);
}

void Server::Shared::Recycle(Place& place) noexcept {
    Cancel(place);
    Forget(place.ask);
    place.ask = 0;
    DisconnectNamedPipe(place.pipe.get());
    Listen(place);
}

void Server::Shared::Forget(const std::uint64_t id) noexcept {
    if (id == 0) return;
    std::scoped_lock lock(mutex);
    std::erase_if(asks, [id](const Ask& ask) { return ask.id == id; });
}

// The I/O of this place's stage is done.
void Server::Shared::Finished(Place& place) {
    // Connected before it was listened for: nothing was started, and nothing
    // else sets the event of a place without I/O.
    if (!std::exchange(place.started, false)) {
        Read(place);
        return;
    }
    DWORD bytes = 0;
    const bool ok =
        GetOverlappedResult(place.pipe.get(), &place.overlapped, &bytes, FALSE) != FALSE;
    switch (place.stage) {
        case Stage::Listening:
            if (ok) {
                Read(place);
            } else {
                Recycle(place);
            }
            return;
        case Stage::Reading:
            // A message longer than any request is not read to its end, and
            // whoever sent it is disconnected, unless it starts as a request of
            // another version does: that one is told so.
            if (ok) {
                Asked(place, bytes);
            } else if (GetLastError() == ERROR_MORE_DATA &&
                       ParseRequest(place.in).error == Result::WrongVersion) {
                Write(place, Result::WrongVersion, {});
            } else {
                Recycle(place);
            }
            return;
        case Stage::Writing:
            if (ok) {
                Close(place);
            } else {
                Recycle(place);
            }
            return;
        case Stage::Closing:
            // The rest of a message that was too long is read past; the client
            // may not have read its answer yet.
            if (ok || GetLastError() == ERROR_MORE_DATA) {
                ReadPast(place);
            } else {
                Recycle(place);
            }
            return;
        case Stage::Waiting:
        case Stage::Broken:
            Recycle(place);
            return;
    }
}

void Server::Shared::Expired(Place& place) {
    if (place.stage != Stage::Waiting) {
        Recycle(place);
        return;
    }
    // Not taken by now: it is gone, and it never fires later.
    Forget(place.ask);
    Write(place, Result::TimedOut, {});
}

void Server::Shared::Deliver() {
    std::vector<std::pair<std::uint64_t, Answer>> ready;
    {
        std::scoped_lock lock(mutex);
        ready.swap(answers);
    }
    for (const auto& [id, answer] : ready) {
        for (const auto& place : places) {
            if (place->stage == Stage::Waiting && place->ask == id) {
                Write(*place, answer.result, answer.json);
            }
        }
    }
}

void Server::Shared::Run() noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"GTG agent pipe");
    try {
        for (const auto& place : places)
            Listen(*place);

        // Until told to stop, or until not one place is left to listen on.
        while (std::any_of(places.begin(), places.end(),
                           [](const auto& place) { return place->stage != Stage::Broken; })) {
            std::vector<HANDLE> handles{stop.get(), wake.get()};
            std::vector<Place*> waiting;
            const ULONGLONG now = GetTickCount64();
            DWORD timeout = INFINITE;
            for (const auto& place : places) {
                if (place->Busy()) {
                    handles.push_back(place->event.get());
                    waiting.push_back(place.get());
                }
                if (place->stage != Stage::Listening && place->stage != Stage::Broken) {
                    const ULONGLONG left = place->deadline > now ? place->deadline - now : 0;
                    timeout = (std::min)(timeout, static_cast<DWORD>(left));
                }
            }

            const DWORD waited = WaitForMultipleObjects(static_cast<DWORD>(handles.size()),
                                                        handles.data(), FALSE, timeout);
            if (waited == WAIT_OBJECT_0 || waited == WAIT_FAILED) break;
            Deliver();
            for (Place* place : waiting) {
                // Deliver only starts writes on places that had no I/O, so
                // none of these has moved on since.
                if (WaitForSingleObject(place->event.get(), 0) == WAIT_OBJECT_0) Finished(*place);
            }
            const ULONGLONG after = GetTickCount64();
            for (const auto& place : places) {
                if (place->stage != Stage::Listening && place->stage != Stage::Broken &&
                    after >= place->deadline) {
                    Expired(*place);
                }
            }
        }
    } catch (...) {
        (void)logging::TryError(L"agent pipe ended after an unexpected failure");
    }

    for (const auto& place : places) {
        Cancel(*place);
        DisconnectNamedPipe(place->pipe.get());
        place->stage = Stage::Broken;
    }
    ended.store(true);
}

}  // namespace gtg::agent
