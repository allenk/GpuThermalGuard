#pragma once

// Ending the process a reader chose in Details: the rules, free of Windows so
// every path can be tested without ending anything. The reader picks one
// process -- the one an app's row names for the sorted column -- and presses
// twice. The process is asked to close as its own window's X would ask; what
// is forced, and when, is decided here.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace gtg::endtask {

// How long the polite request is given. Windows itself calls a window not
// responding after 5 s without pumping, so by the end of this wait a hung
// window says so.
inline constexpr std::uint32_t kPoliteWaitMs = 5'000;
// How long a forced process is given to be gone. TerminateProcess only starts
// the end; a process caught in a driver's I/O stays until that returns.
inline constexpr std::uint32_t kForceWaitMs = 3'000;
// How long a first press keeps the control armed for the second.
inline constexpr std::uint64_t kConfirmMs = 3'000;
// The busy indicator over the control: up at least this long, so a job that
// is over at once does not flash past; its result held this long, longer
// than a reclaim's figure because it is words.
inline constexpr std::uint64_t kMinimumVisibleMs = 700;
inline constexpr std::uint64_t kResultHoldMs = 2'200;
// The longest a job takes, both waits and a margin for the queries; the
// indicator comes down at twice this whatever the job is doing.
inline constexpr std::uint64_t kWorkBudgetMs = kPoliteWaitMs + kForceWaitMs + 2'000;

// The process the reader chose, as the table named it: its id and creation
// time, so a process that has since exited and whose id was reused is never
// the one ended, and the app's name for the log.
struct Target {
    std::uint32_t pid{};
    std::uint64_t created{};   // FILETIME of creation, as one number
    std::wstring name;

    [[nodiscard]] bool operator==(const Target&) const = default;
};

// Polite asks first; Force goes straight to the end, for a reader who saw the
// polite request answered and the app stay open.
enum class Mode : std::uint8_t { Polite, Force };

// What is never ended, whoever asks.
enum class Refusal : std::uint8_t {
    None,
    // GTG's own processes: ending the worker would drop the protection that
    // is GTG's whole purpose.
    Gtg,
    // Windows stops (a bugcheck) when a critical process ends.
    Critical,
    // A process the kernel names, with no executable: System, Registry,
    // Memory Compression, a VM's memory.
    NoImage,
    // The desktop shell: restarting Explorer is a different action.
    Shell,
};

// What was learned of the live process before anything is sent. A question
// that could not be answered is answered the cautious way by whoever fills
// this in: critical when the flag cannot be read.
struct Facts {
    bool gtg{};
    bool critical{};
    bool has_image{};
    bool shell{};
    std::wstring image;   // for the log; empty without one
};

[[nodiscard]] constexpr Refusal RefusalOf(const Facts& facts) noexcept {
    if (facts.gtg) return Refusal::Gtg;
    if (facts.critical) return Refusal::Critical;
    if (!facts.has_image) return Refusal::NoImage;
    if (facts.shell) return Refusal::Shell;
    return Refusal::None;
}

// How a job ended.
enum class Outcome : std::uint8_t {
    // It closed when asked.
    Closed,
    // It was forced and is gone.
    Ended,
    // It answered the request and stayed open -- most often to ask "save
    // changes?" -- and nothing was forced.
    StillOpen,
    // It was not there, or its id now belongs to another process.
    Gone,
    // One of the refusals.
    Refused,
    // Windows refused: to let it be checked, or to let it be ended.
    Denied,
    // Forced, and still there after kForceWaitMs: held in the kernel.
    Stuck,
    // GTG was exiting; nothing further was sent and nothing was forced.
    Abandoned,
    // The job could not run at all.
    Failed,
};

struct Report {
    Outcome outcome{Outcome::Failed};
    Refusal refusal{Refusal::None};
    Mode mode{Mode::Polite};
    // Windows the polite request was posted to.
    int asked{};
    bool forced{};
    std::wstring image;
    std::uint64_t elapsed_ms{};

    [[nodiscard]] bool operator==(const Report&) const = default;
};

// The answers the sequence needs from Windows, behind an interface so a test
// can give every answer. One instance serves one job: Open pins the process,
// and every later call is about that process.
class Os {
public:
    enum class Opened : std::uint8_t { Ok, Gone, Denied };
    enum class Waited : std::uint8_t { Exited, TimedOut, Cancelled };
    enum class Terminated : std::uint8_t { Ok, Denied };

    virtual ~Os() = default;
    // Opens the target and checks its creation time; Gone when it is not
    // there, has exited, or another process has its id.
    virtual Opened Open(const Target& target) = 0;
    virtual Facts Inspect() = 0;
    // Posts WM_CLOSE to each of its visible, unowned top-level windows and
    // says to how many it was delivered. Never waits on a window.
    virtual int AskToClose() = 0;
    // Waits for the process to exit, at most `ms`, or until GTG cancels.
    virtual Waited Wait(std::uint32_t ms) = 0;
    // Whether any of its main windows has stopped responding.
    virtual bool Hung() = 0;
    virtual Terminated Terminate() = 0;
};

// The step after the polite request's wait ran out with the process still
// there: force a hung window -- Windows' own "not responding, end now" -- and
// stop otherwise. A responsive app that did not close is answering in its own
// way, and forcing it would throw away the work the request gave the reader a
// chance to keep.
enum class AfterWait : std::uint8_t { Force, StillOpen };

[[nodiscard]] constexpr AfterWait Decide(const bool hung) noexcept {
    return hung ? AfterWait::Force : AfterWait::StillOpen;
}

struct Timings {
    std::uint32_t polite_ms{kPoliteWaitMs};
    std::uint32_t force_ms{kForceWaitMs};
};

// The whole sequence. Checks before anything is sent, then asks, then forces
// only where the rules say; a cancel stops it where it stands and never leads
// to a force.
[[nodiscard]] inline Report Run(Os& os, const Target& target, const Mode mode,
                                const Timings timings = {}) {
    Report report;
    report.mode = mode;
    switch (os.Open(target)) {
        case Os::Opened::Ok:
            break;
        case Os::Opened::Gone:
            report.outcome = Outcome::Gone;
            return report;
        case Os::Opened::Denied:
            report.outcome = Outcome::Denied;
            return report;
    }
    const Facts facts = os.Inspect();
    report.image = facts.image;
    report.refusal = RefusalOf(facts);
    if (report.refusal != Refusal::None) {
        report.outcome = Outcome::Refused;
        return report;
    }

    if (mode == Mode::Polite) {
        report.asked = os.AskToClose();
        // Without a window that took the request there is nothing polite to
        // wait for: a script in a terminal, a background program, a packaged
        // app whose window belongs to its frame host.
        if (report.asked > 0) {
            switch (os.Wait(timings.polite_ms)) {
                case Os::Waited::Exited:
                    report.outcome = Outcome::Closed;
                    return report;
                case Os::Waited::Cancelled:
                    report.outcome = Outcome::Abandoned;
                    return report;
                case Os::Waited::TimedOut:
                    break;
            }
            if (Decide(os.Hung()) == AfterWait::StillOpen) {
                report.outcome = Outcome::StillOpen;
                return report;
            }
        }
    }

    if (os.Terminate() == Os::Terminated::Denied) {
        report.outcome = Outcome::Denied;
        return report;
    }
    report.forced = true;
    switch (os.Wait(timings.force_ms)) {
        case Os::Waited::Exited:
            report.outcome = Outcome::Ended;
            break;
        case Os::Waited::TimedOut:
            report.outcome = Outcome::Stuck;
            break;
        case Os::Waited::Cancelled:
            report.outcome = Outcome::Abandoned;
            break;
    }
    return report;
}

[[nodiscard]] constexpr std::wstring_view OutcomeToken(const Outcome outcome) noexcept {
    switch (outcome) {
        case Outcome::Closed:
            return L"closed";
        case Outcome::Ended:
            return L"ended";
        case Outcome::StillOpen:
            return L"still-open";
        case Outcome::Gone:
            return L"gone";
        case Outcome::Refused:
            return L"refused";
        case Outcome::Denied:
            return L"denied";
        case Outcome::Stuck:
            return L"stuck";
        case Outcome::Abandoned:
            return L"abandoned";
        case Outcome::Failed:
            break;
    }
    return L"failed";
}

[[nodiscard]] constexpr std::wstring_view RefusalToken(const Refusal refusal) noexcept {
    switch (refusal) {
        case Refusal::Gtg:
            return L"gtg";
        case Refusal::Critical:
            return L"critical";
        case Refusal::NoImage:
            return L"no-image";
        case Refusal::Shell:
            return L"shell";
        case Refusal::None:
            break;
    }
    return L"none";
}

// A path's last component: the executable's file name.
[[nodiscard]] constexpr std::wstring_view FileNameOf(const std::wstring_view path) noexcept {
    const std::size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring_view::npos ? path : path.substr(slash + 1);
}

// Whether a process's image is a file at all, as the process list gives one:
// a drive or UNC path. The kernel's own processes have none, or only a bare
// name ("Registry").
[[nodiscard]] constexpr bool IsImagePath(const std::wstring_view path) noexcept {
    return path.size() >= 3 && path.find(L'\\') != std::wstring_view::npos &&
           !FileNameOf(path).empty();
}

// A name or path made safe for one quoted field of the log: a quote becomes
// an apostrophe and a control character a question mark, so a name read from
// another program's resources cannot end the field or the line.
[[nodiscard]] inline std::wstring LogText(const std::wstring_view text) {
    std::wstring safe(text);
    for (wchar_t& c : safe) {
        if (c == L'"') {
            c = L'\'';
        } else if (c < 0x20 || c == 0x7F) {
            c = L'?';
        }
    }
    return safe;
}

}  // namespace gtg::endtask
