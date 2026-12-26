#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>

// What a program without administrator rights may ask GTG over the agent pipe.
//
// GTG runs elevated, so its side parses no text: a request is 32 bytes with
// every field checked, and no string, path or name of the caller's ever enters
// GTG. A reply is a 16-byte header and at most 64 KiB of UTF-8 JSON, built by
// GTG. One request per connection.
//
// There is no operation that changes what an agent is allowed to do. The
// reader sets that in GTG's window; the pipe can only read it.
//
// The two ends are updated together, but an agent keeps the program it started,
// so either end may be the older one. For that:
//   - A version only grows: operations, results, refusal codes and members of
//     the JSON are added. None changes its meaning or goes away.
//   - The first 8 bytes of a request and the 16 bytes of a reply's header are
//     the same in every version, and `reserved` stays 0: an older end refuses
//     a reply in which it is not. "Another version" can then always be said and
//     understood.
//   - kVersion changes only when an older end would misunderstand a newer one.
//   - Every JSON answer names GTG's release in `gtg_version`.
namespace gtg::agent {

inline constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\GpuThermalGuard.agent.v1";

inline constexpr std::uint16_t kVersion = 1;
inline constexpr std::uint32_t kRequestMagic = 0x51415447;  // "GTAQ"
inline constexpr std::uint32_t kReplyMagic = 0x52415447;    // "GTAR"
inline constexpr std::size_t kMaxReplyBytes = 64 * 1024;

enum class Operation : std::uint16_t {
    Status = 1,
    TopApps = 2,
    Hosts = 3,
    Events = 4,
    Try = 5,      // a working limit for a while, not saved
    Apply = 6,    // write and save, as Save & Apply does
    Revert = 7,   // end a trial, or put back what the first Apply replaced
    Restore = 8,  // the Restore button
};

[[nodiscard]] constexpr bool Changes(const Operation operation) noexcept {
    return operation >= Operation::Try;
}

// Which of a request's values are set.
namespace field {
inline constexpr std::uint32_t kWorkingLimit = 1U << 0;
inline constexpr std::uint32_t kSafePower = 1U << 1;
inline constexpr std::uint32_t kTrigger = 1U << 2;
inline constexpr std::uint32_t kAutoRestore = 1U << 3;
inline constexpr std::uint32_t kSeconds = 1U << 4;
inline constexpr std::uint32_t kSettings = kWorkingLimit | kSafePower | kTrigger | kAutoRestore;
}  // namespace field

inline constexpr std::uint32_t kMinimumTrialSeconds = 60;
inline constexpr std::uint32_t kMaximumTrialSeconds = 3'600;
// Bounds no card or setting reaches, so arithmetic on a request never
// overflows. What a setting may be is decided later, by the same check the
// window uses.
inline constexpr std::uint32_t kMaximumWatts = 10'000;
inline constexpr std::uint32_t kMaximumCelsius = 1'000;

// Little-endian, as both ends are the same machine.
struct Request {
    std::uint32_t magic{kRequestMagic};
    std::uint16_t version{kVersion};
    Operation operation{Operation::Status};
    std::uint32_t fields{};
    std::uint32_t working_limit_w{};
    std::uint32_t safe_power_w{};
    std::uint32_t trigger_c{};
    std::uint32_t auto_restore{};
    std::uint32_t seconds{};

    [[nodiscard]] bool operator==(const Request&) const = default;
};

static_assert(sizeof(Request) == 32 && std::is_trivially_copyable_v<Request>);

// What a request of any version, and of any length, starts with.
struct RequestStart {
    std::uint32_t magic{};
    std::uint16_t version{};
    std::uint16_t operation{};
};

static_assert(sizeof(RequestStart) == 8 && offsetof(Request, version) == 4 &&
              offsetof(Request, operation) == 6 && offsetof(Request, fields) == 8);

enum class Result : std::uint16_t {
    Ok = 0,            // the body answers the request
    Refused = 1,       // the body says why
    Malformed = 2,     // not a request; no body
    WrongVersion = 3,  // `version` is GTG's; no body
    TimedOut = 4,      // GTG did not get to it in time; no body
    Failed = 5,        // the answer could not be made; no body
    Unsupported = 6,   // an operation this GTG does not know; no body
};

struct ReplyHeader {
    std::uint32_t magic{kReplyMagic};
    std::uint16_t version{kVersion};
    Result result{Result::Ok};
    std::uint32_t length{};  // of the JSON that follows
    std::uint32_t reserved{};

    [[nodiscard]] bool operator==(const ReplyHeader&) const = default;
};

static_assert(sizeof(ReplyHeader) == 16 && std::is_trivially_copyable_v<ReplyHeader>);

// How long GTG has to answer: what the dashboard already holds comes on its
// next 200 ms tick; a change waits for the protection worker, and the apps for
// a sweep or two.
[[nodiscard]] constexpr std::uint32_t DeadlineMs(const Operation operation) noexcept {
    return Changes(operation) || operation == Operation::TopApps ? 5'000U : 2'000U;
}

struct ParsedRequest {
    std::optional<Request> request;
    // Why there is none.
    Result error{Result::Malformed};
};

// Everything about a request that does not depend on GTG's state. A value sent
// without its field flag, or a flag the operation does not take, is refused
// rather than ignored: whoever sent it meant something this GTG would not do.
[[nodiscard]] inline ParsedRequest ParseRequest(const std::span<const std::byte> bytes) noexcept {
    // The version before the length: another version's requests may be longer.
    RequestStart start;
    if (bytes.size() < sizeof(start)) return {};
    std::memcpy(&start, bytes.data(), sizeof(start));
    if (start.magic != kRequestMagic) return {};
    if (start.version != kVersion) return {std::nullopt, Result::WrongVersion};

    if (bytes.size() != sizeof(Request)) return {};
    Request request;
    std::memcpy(&request, bytes.data(), sizeof(request));

    std::uint32_t allowed = 0;
    switch (request.operation) {
        case Operation::Status:
        case Operation::TopApps:
        case Operation::Hosts:
        case Operation::Events:
        case Operation::Revert:
        case Operation::Restore:
            break;
        case Operation::Try:
            allowed = field::kWorkingLimit | field::kSeconds;
            if (request.fields != allowed) return {};
            break;
        case Operation::Apply:
            allowed = field::kSettings;
            if ((request.fields & allowed) == 0) return {};
            break;
        default:
            return {std::nullopt, Result::Unsupported};
    }
    if ((request.fields & ~allowed) != 0) return {};

    struct Bound {
        std::uint32_t flag;
        std::uint32_t value;
        std::uint32_t lowest;
        std::uint32_t highest;
    };

    const std::array<Bound, 5> bounds{
        {{field::kWorkingLimit, request.working_limit_w, 1, kMaximumWatts},
         {field::kSafePower, request.safe_power_w, 1, kMaximumWatts},
         {field::kTrigger, request.trigger_c, 1, kMaximumCelsius},
         {field::kAutoRestore, request.auto_restore, 0, 1},
         {field::kSeconds, request.seconds, kMinimumTrialSeconds, kMaximumTrialSeconds}}};
    for (const Bound& bound : bounds) {
        const bool set = (request.fields & bound.flag) != 0;
        if (!set && bound.value != 0) return {};
        if (set && (bound.value < bound.lowest || bound.value > bound.highest)) return {};
    }
    return {request, Result::Ok};
}

// The start of a reply, checked before its length is believed.
[[nodiscard]] inline std::optional<ReplyHeader> ParseReplyHeader(
    const std::span<const std::byte> bytes) noexcept {
    if (bytes.size() < sizeof(ReplyHeader)) return std::nullopt;
    ReplyHeader header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (header.magic != kReplyMagic || header.length > kMaxReplyBytes || header.reserved != 0) {
        return std::nullopt;
    }
    return header;
}

}  // namespace gtg::agent
