#pragma once

#include <cstdint>
#include <string>

#include "agent/protocol.hpp"

// The asking end of GTG's agent pipe: one request, one answer, and a limit on
// how long either may take.
namespace gtg::mcp {

struct PipeOptions {
    std::wstring name{agent::kPipeName};
    // Whose pipe is believed. Only a program with administrator rights can
    // make one that Administrators own, which GTG's is; the test programs,
    // which have none, look for the user's own.
    bool administrators_own{true};
};

struct PipeReply {
    enum class Status {
        Answered,      // `result` and `json` are GTG's
        NotRunning,    // no such pipe: GTG is closed, or agents are not allowed
        NotGtg,        // the pipe is not one GTG could have made
        NoAccess,      // this user may not connect
        Busy,          // every place stayed taken
        WrongVersion,  // GTG speaks `version`
        NoAnswer,      // GTG closed, or did not answer in time, after it was asked
        Failed,        // anything else; see `error`
    };

    Status status{Status::Failed};
    agent::Result result{agent::Result::Failed};
    std::string json;
    std::uint16_t version{};
    unsigned long error{};
    // The request had left before it went wrong, so it may have been done.
    bool sent{};
};

[[nodiscard]] PipeReply AskGtg(const agent::Request& request, const PipeOptions& options = {});

}  // namespace gtg::mcp
