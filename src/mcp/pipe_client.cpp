#include "mcp/pipe_client.hpp"

#include <windows.h>

#include <aclapi.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace gtg::mcp {
namespace {

using Status = PipeReply::Status;

// What the pipe grants, spelled out: GENERIC_WRITE would also ask to add an
// instance to the pipe, which nobody but GTG may.
constexpr DWORD kAccess =
    (FILE_GENERIC_READ | FILE_GENERIC_WRITE) & ~static_cast<DWORD>(FILE_CREATE_PIPE_INSTANCE);

// Beyond the time GTG itself takes to answer.
constexpr DWORD kGraceMs = 1'000;

class Handle {
public:
    explicit Handle(const HANDLE handle) noexcept
        : handle_(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}

    ~Handle() {
        if (handle_ != nullptr) CloseHandle(handle_);
    }

    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    [[nodiscard]] HANDLE get() const noexcept { return handle_; }

    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    HANDLE handle_;
};

DWORD Left(const ULONGLONG deadline) noexcept {
    const ULONGLONG now = GetTickCount64();
    return now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
}

// Finishes what was started on `overlapped`, or takes it back. Nothing is
// pending when this returns, so the buffer may go.
bool Finish(const HANDLE pipe, OVERLAPPED& overlapped, const ULONGLONG deadline, DWORD& bytes,
            DWORD& error) noexcept {
    if (WaitForSingleObject(overlapped.hEvent, Left(deadline)) != WAIT_OBJECT_0) {
        (void)CancelIoEx(pipe, &overlapped);
        const bool done = GetOverlappedResult(pipe, &overlapped, &bytes, TRUE) != FALSE;
        error = done ? ERROR_SUCCESS : ERROR_TIMEOUT;
        return done;
    }
    if (GetOverlappedResult(pipe, &overlapped, &bytes, FALSE)) return true;
    error = GetLastError();
    return false;
}

// Whether GTG could have made this pipe; nothing when it cannot be told, since
// the other end has gone.
std::optional<bool> OwnerIsRight(const HANDLE pipe, const bool administrators_own) noexcept {
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr,
                        nullptr, nullptr, &descriptor) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    bool right = false;
    if (administrators_own) {
        right = IsWellKnownSid(owner, WinBuiltinAdministratorsSid) != FALSE;
    } else {
        HANDLE raw = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) {
            const Handle token(raw);
            alignas(TOKEN_USER) std::array<std::byte, 256> user{};
            DWORD size = 0;
            right = GetTokenInformation(token.get(), TokenUser, user.data(),
                                        static_cast<DWORD>(user.size()), &size) != FALSE &&
                    EqualSid(owner, reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid);
        }
    }
    LocalFree(descriptor);
    return right;
}

PipeReply Problem(const Status status, const DWORD error, const bool sent = false) {
    PipeReply reply;
    reply.status = status;
    reply.error = error;
    reply.sent = sent;
    return reply;
}

}  // namespace

PipeReply AskGtg(const agent::Request& request, const PipeOptions& options) {
    const ULONGLONG deadline = GetTickCount64() + agent::DeadlineMs(request.operation) + kGraceMs;

    HANDLE raw = INVALID_HANDLE_VALUE;
    while (true) {
        // The other end learns who asks and nothing it could act with.
        raw = CreateFileW(options.name.c_str(), kAccess, 0, nullptr, OPEN_EXISTING,
                          FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                          nullptr);
        if (raw != INVALID_HANDLE_VALUE) break;
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) return Problem(Status::NotRunning, error);
        if (error == ERROR_ACCESS_DENIED) return Problem(Status::NoAccess, error);
        if (error != ERROR_PIPE_BUSY) return Problem(Status::Failed, error);
        const DWORD left = Left(deadline);
        if (left == 0) return Problem(Status::Busy, error);
        // Nothing to learn from its failure that the next try does not say.
        (void)WaitNamedPipeW(options.name.c_str(), (std::min)(left, 500UL));
    }
    const Handle pipe(raw);
    const auto right_owner = OwnerIsRight(pipe.get(), options.administrators_own);
    if (!right_owner) return Problem(Status::NoAnswer, ERROR_PIPE_NOT_CONNECTED);
    if (!*right_owner) return Problem(Status::NotGtg, 0);

    const Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return Problem(Status::Failed, GetLastError());
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(pipe.get(), &mode, nullptr, nullptr)) {
        return Problem(Status::Failed, GetLastError());
    }

    OVERLAPPED overlapped{};
    overlapped.hEvent = event.get();
    DWORD bytes = 0;
    DWORD error = ERROR_SUCCESS;
    if (!WriteFile(pipe.get(), &request, sizeof(request), nullptr, &overlapped) &&
        GetLastError() != ERROR_IO_PENDING) {
        return Problem(Status::Failed, GetLastError());
    }
    if (!Finish(pipe.get(), overlapped, deadline, bytes, error) || bytes != sizeof(request)) {
        return Problem(Status::NoAnswer, error, true);
    }

    std::vector<std::byte> buffer(sizeof(agent::ReplyHeader) + agent::kMaxReplyBytes);
    ResetEvent(event.get());
    overlapped = {};
    overlapped.hEvent = event.get();
    if (!ReadFile(pipe.get(), buffer.data(), static_cast<DWORD>(buffer.size()), nullptr,
                  &overlapped) &&
        GetLastError() != ERROR_IO_PENDING) {
        return Problem(Status::NoAnswer, GetLastError(), true);
    }
    if (!Finish(pipe.get(), overlapped, deadline, bytes, error)) {
        return Problem(Status::NoAnswer, error, true);
    }

    const auto received = std::span<const std::byte>(buffer).first(bytes);
    const auto header = agent::ParseReplyHeader(received);
    if (!header || received.size() != sizeof(agent::ReplyHeader) + header->length) {
        return Problem(Status::Failed, ERROR_INVALID_DATA, true);
    }
    PipeReply reply;
    reply.status =
        header->result == agent::Result::WrongVersion ? Status::WrongVersion : Status::Answered;
    reply.result = header->result;
    reply.version = header->version;
    reply.sent = true;
    const auto body = received.subspan(sizeof(agent::ReplyHeader));
    reply.json.assign(reinterpret_cast<const char*>(body.data()), body.size());
    return reply;
}

}  // namespace gtg::mcp
