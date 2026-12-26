#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "agent/protocol.hpp"

// GTG's end of the agent pipe: one thread, asleep while nobody asks.
//
// It reads a request, checks its bytes, and leaves it for the UI, whose 200 ms
// tick decides and answers. It never touches the card, the settings or the
// Service pipe, and it holds no lock while it waits. A client that connects
// and says nothing, or never reads its answer, costs its one place for two
// seconds.
//
// Who may connect: the user GTG runs as, and SYSTEM. The pipe belongs to
// Administrators, which a program without administrator rights cannot claim for
// a pipe of its own, so a client that checks the owner cannot be answered by
// an impostor; and that user may connect but not add an instance to the pipe.
namespace gtg::agent {

struct Caller {
    std::uint32_t pid{};
    std::wstring image;  // the file name, for the journal; empty if unknown
};

struct Ask {
    std::uint64_t id{};
    Request request;
    Caller caller;
};

struct Answer {
    Result result{Result::Ok};
    std::string json;
};

class Server {
public:
    struct Options {
        std::wstring pipe{kPipeName};
        // Off only in tests: naming Administrators as the owner needs
        // administrator rights. The pipe is then the user's own.
        bool administrators_own{true};
        int instances{4};
        // How long a client may take to send its request and to read its
        // answer, and how long the UI may take (0: DeadlineMs).
        std::uint32_t client_deadline_ms{2'000};
        std::uint32_t answer_deadline_ms{0};
    };

    Server() = default;

    ~Server() { Stop(); }

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Creates the pipe and the thread. False, with a Win32 error, when the
    // name is taken or the pipe cannot be made.
    [[nodiscard]] bool Start(Options options, unsigned long& error);
    // Disconnects every client and joins the thread, which only ever waits for
    // events it is woken from.
    void Stop() noexcept;

    // Someone is listening. False after a failure that ended the thread, so the
    // owner starts it again.
    [[nodiscard]] bool Running() const noexcept;

    // The oldest request not taken yet. One that was not taken before its
    // deadline is gone: it never fires later.
    [[nodiscard]] std::optional<Ask> Take();
    // Ignored when the client has gone or its deadline has passed.
    void Reply(std::uint64_t id, Answer answer);

    struct Shared;

private:
    std::shared_ptr<Shared> shared_;
    std::thread thread_;
};

// The pipe's security descriptor, for the user with this SID. With one
// instance, or with Administrators as the owner, that user may read and write
// and nothing more.
[[nodiscard]] std::wstring PipeSecurity(const std::wstring& user_sid, bool administrators_own,
                                        int instances);

// The SID of this process's user, or empty.
[[nodiscard]] std::wstring CurrentUserSid();

}  // namespace gtg::agent
