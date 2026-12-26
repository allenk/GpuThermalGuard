#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "drvevent/hints.hpp"
#include "drvevent/watcher.hpp"

// What the System log and the registry can add to an alert that is already up:
// how often this happened, hardware errors around it, which driver it was.
//
// Read once per alert, on a thread that exists for that only. Nothing waits for
// it: the alert, the request for safe power and the note for the next start are
// all out before it begins.
namespace gtg::drvevent {

struct Found {
    // The last episode asked for; none when the log holds none.
    std::optional<Episode> episode;
    Facts facts;
};

class Lookup {
public:
    Lookup() = default;

    ~Lookup() { Stop(); }

    Lookup(const Lookup&) = delete;
    Lookup& operator=(const Lookup&) = delete;

    // Looks for the log's last episode, or its last reset, and calls `done` on
    // the look-up's thread. One at a time: while one runs, only the newest of
    // those asked for after it is kept. False when it could not be started.
    [[nodiscard]] bool Start(const WevtApi& api, bool resets_only,
                             std::function<void(const Found&)> done) noexcept;
    // Nothing is called back once this returns. Waits at most 2 s for a read in
    // progress.
    void Stop() noexcept;

private:
    struct State;

    std::mutex starting_;
    std::shared_ptr<State> state_;
    std::thread thread_;
};

// The file name of the program in front, or nothing. A window that only hosts
// a Store app gives the app's own.
[[nodiscard]] std::wstring ProgramInFront();

}  // namespace gtg::drvevent
