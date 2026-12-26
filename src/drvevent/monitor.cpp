#include "drvevent/monitor.hpp"

#include <format>
#include <string>
#include <utility>

#include "logging/logger.hpp"

namespace gtg::drvevent {
namespace {

// One line, however long the driver's words are.
std::wstring Quoted(const std::wstring& text) {
    std::wstring line = text.substr(0, 160);
    for (wchar_t& c : line) {
        if (c < L' ' || c == L'"') c = L' ';
    }
    return line;
}

}  // namespace

Monitor::Monitor(MonitorOptions options)
    : options_(std::move(options)), alert_([this] {
          AlertOptions alert = options_.alert;
          alert.on_dismissed = [save = options_.save_reviewed](const AlertView& view) {
              logging::Info(std::format(L"DRIVER ALERT dismissed; resets={} errors={}", view.resets,
                                        view.errors));
              // Only the one that says how to look into it counts as read.
              if (PageOf(view) == Page::Review && save) save(view.last_record);
          };
          alert.program_in_front = [this] {
              if (options_.alert.program_in_front) program_ = options_.alert.program_in_front();
              return program_;
          };
          return alert;
      }()) {}

void Monitor::Start(std::function<void()> ask_safe_power) {
    ask_safe_power_ = std::move(ask_safe_power);
    started_ms_ = UnixNowMs() - static_cast<std::int64_t>(GetTickCount64());
    if (options_.load_reset && options_.load_reset()) {
        std::scoped_lock lock(power_mutex_);
        held_ = true;
        waiting_since_ = GetTickCount64();
    }

    if (!options_.api) {
        logging::Error(L"DRIVER EVENTS unavailable: this Windows has no wevtapi.dll");
        return;
    }
    WatcherOptions watcher;
    watcher.api = options_.api;
    watcher.audit_ms = options_.audit_ms;
    watcher.retry_ms = options_.retry_ms;
    watcher.load_mark = [this] {
        if (options_.load_mark) start_mark_ = options_.load_mark();
        newest_ = start_mark_.value_or(0);
        return start_mark_;
    };
    watcher.save_mark = [this](const std::uint64_t record) {
        newest_ = record;
        if (options_.save_mark) options_.save_mark(record);
    };
    watcher.on_event = [this](const Event& event) {
        OnEvent(event);
    };
    watcher.on_caught_up = [this] {
        OnCaughtUp();
    };
    if (!watcher_.Start(std::move(watcher))) {
        logging::Error(L"DRIVER EVENTS unavailable: the thread could not be started");
    }
}

void Monitor::SafePowerChanged(supervision::SafePower state, const unsigned int watts) {
    using supervision::SafePower;
    bool released = false;
    {
        std::scoped_lock lock(power_mutex_);
        const std::uint64_t now = GetTickCount64();
        if (state == SafePower::Pending && !held_) {
            state = SafePower::Released;  // no reset is waiting for anything
        } else if (state == SafePower::Pending) {
            if (!settled_ && now - waiting_since_ >= options_.confirm_ms) {
                settled_ = SafePower::Unverified;
            }
            state = settled_.value_or(state);
        } else {
            // A write that failed and a restore by the reader both outlast the
            // Tray that reported them. Safe power has to be read back again.
            settled_.reset();
            if (state == SafePower::Unverified) settled_ = state;
            waiting_since_ = now;
            released = held_ && state == SafePower::Released;
            held_ = state != SafePower::Released;
        }
    }
    alert_.SetSafePower(state, watts);
    // Whoever restores normal power has made up their mind about the reset.
    if (released && newest_ > 0 && options_.save_reviewed) options_.save_reviewed(newest_);
}

void Monitor::ShowLast() {
    if (!alert_.ShowAgain()) LookUp(Purpose::Asked);
}

void Monitor::Stop() noexcept {
    watcher_.Stop();
    lookup_.Stop();
    alert_.Close();
}

void Monitor::OnEvent(const Event& event) {
    const Kind kind = Classify(event);
    if (kind == Kind::None) return;
    const bool last_session = IsAboutLastSession(event) || event.unix_ms < started_ms_;
    const std::int64_t age = UnixNowMs() - event.unix_ms;
    const wchar_t* what = kind == Kind::Reset ? L"reset" : L"error";
    if (kind == Kind::Error && (last_session || age >= kStaleErrorMs)) {
        logging::Info(std::format(L"DRIVER {} from before; record={} age_s={} \"{}\"", what,
                                  event.record, age / 1'000, Quoted(event.text)));
        return;
    }

    if (kind == Kind::Reset) {
        std::scoped_lock lock(power_mutex_);
        if (!held_) waiting_since_ = GetTickCount64();
        held_ = true;
    }
    program_.clear();

    // The alert first: nothing it says depends on the power limit. Then the
    // worker, then the registry, which a reset may leave no time for.
    const Step step = alert_.Observe({.kind = kind,
                                      .unix_ms = event.unix_ms,
                                      .last_session = last_session,
                                      .crash = IsAboutLastSession(event),
                                      .just_now = !last_session && age < kInFrontMs,
                                      .record = event.record},
                                     event);
    if (step.ask_safe_power) {
        {
            std::scoped_lock lock(power_mutex_);
            waiting_since_ = GetTickCount64();
            settled_.reset();
        }
        if (ask_safe_power_) ask_safe_power_();
        if (options_.save_reset) options_.save_reset();
    }
    if (step.raise) {
        logging::Warning(std::format(
            L"DRIVER {} reported; alert raised, safe power asked={} last_session={} source={} {} "
            L"record={} age_ms={} \"{}\"",
            what, step.ask_safe_power, last_session, event.provider, event.id, event.record, age,
            Quoted(event.text)));
        if (!program_.empty() && options_.save_program) {
            options_.save_program({event.record, program_});
        }
        LookUp(kind == Kind::Reset && last_session ? Purpose::Restart : Purpose::Live);
    }
}

// Everything written before GTG started has been handled. A reset an earlier
// run heard of is not among it, and may still be waiting to be looked into.
void Monitor::OnCaughtUp() {
    if (!options_.load_reviewed || !options_.save_reviewed) return;
    const auto reviewed = options_.load_reviewed();
    if (!reviewed) {
        options_.save_reviewed(start_mark_.value_or(newest_));
        return;
    }
    // The numbers start over when the log is cleared.
    reviewed_ = *reviewed > newest_ ? 0 : *reviewed;
    if (!alert_.Up()) LookUp(Purpose::Restart);
}

void Monitor::LookUp(const Purpose purpose) {
    Found none;
    none.facts.looked = none.facts.unreadable = true;
    if (!options_.api) {
        OnFound(purpose, none);
        return;
    }
    if (!lookup_.Start(*options_.api, purpose == Purpose::Restart,
                       [this, purpose](const Found& found) { OnFound(purpose, found); })) {
        logging::Error(L"DRIVER LOOK-UP could not be started");
        OnFound(purpose, none);
    }
}

void Monitor::OnFound(const Purpose purpose, const Found& found) {
    if (purpose == Purpose::Live || (purpose == Purpose::Restart && !found.episode)) {
        alert_.SetFound(found.facts);
        return;
    }
    if (!found.episode) {
        alert_.ShowFromLog({}, found.facts, true);
        return;
    }

    const Episode& episode = *found.episode;
    if (purpose == Purpose::Restart && !alert_.Up() && episode.last_record <= reviewed_) return;
    Facts facts = found.facts;
    if (options_.load_program) {
        EventProgram program = options_.load_program();
        if (program.record >= episode.first_record && program.record <= episode.last_record) {
            facts.program = std::move(program.name);
        }
    }
    const AlertView view = ViewOf(episode, started_ms_);
    logging::Info(std::format(
        L"DRIVER ALERT from the log; asked={} resets={} errors={} crashed={} last_session={} "
        L"records={}-{}",
        purpose == Purpose::Asked, view.resets, view.errors, view.crashed, view.last_session,
        episode.first_record, episode.last_record));
    alert_.ShowFromLog(view, facts, purpose == Purpose::Asked);
}

}  // namespace gtg::drvevent
