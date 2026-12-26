#pragma once

#include <cstdint>
#include <deque>
#include <optional>

#include "net/throughput.hpp"

// Network throughput over the retained window.
//
// Its own ring, like RAM's and FPS's, and for the same reason: the 200 ms
// thermal ring is the protection path's record and nothing presentational
// belongs in it.
namespace gtg::net {

struct HistorySample {
    std::uint64_t monotonic_ms{};
    // Bytes per second, as floats. Absent means the reading was refused --
    // an adapter that reset, a gap too long to average over -- and a gap in
    // the curve is the honest drawing of that.
    std::optional<float> received_bytes_per_second;
    std::optional<float> sent_bytes_per_second;
};

class History final {
public:
    static constexpr std::uint64_t kRetainedDurationMs = 60ULL * 60ULL * 1000ULL;
    // Sampled on the same 200 ms tick as RAM, so its curve begins at the same
    // instant as the records drawn beside it rather than visibly later.
    static constexpr std::size_t kMaxSamples = 18'001;

    // The span every rate is taken over: sampled each tick, measured over the
    // trailing second.
    //
    // A single 200 ms difference is true and still the wrong answer. The owner
    // saw the cell print 113.8 MB/s -- a saturated gigabit link, for those
    // 200 ms -- beside a downloader reporting 286.6 Mbps, about 34 MiB/s. The
    // counters were not the cause: on this machine's I225-V they move every
    // 2.5 to 50 ms. The traffic is. A download arrives in bursts, and over
    // 200 ms the same traffic reads anywhere from zero to the whole link.
    //
    // One second is what Task Manager shows, and Task Manager is what a reader
    // checks the number against. On the 15.6 ms clock the tick runs on, a
    // second also cuts the timing error of each reading to a fifth.
    static constexpr std::uint64_t kRateWindowMs = 1'000;

    // Takes counters rather than rates, because a rate needs earlier readings
    // and this is the only place that has them. A refused difference is
    // stored as an absent sample rather than dropped: the reader should see
    // that the link stopped reporting, not a curve that quietly joins across
    // the hole.
    void Record(const std::uint64_t monotonic_ms, const Counters& counters) {
        if (!samples_.empty() && monotonic_ms < samples_.back().monotonic_ms) return;

        // A reading that does not continue the last one -- another adapter,
        // counters that went backwards because it reset, or a clock that did
        // -- starts the window again. A base from before it would pass the
        // checks in RateBetween whenever the new counters happen to be larger,
        // and the difference would be a number no link ever carried.
        if (!window_.empty() && !Continues(window_.back(), counters)) window_.clear();

        // The base is the newest reading at least a window old. One older than
        // any usable gap goes too, so a stalled tick costs one hole in the
        // curve rather than a second of them.
        while (window_.size() > 1 &&
               (counters.monotonic_ms - window_[1].monotonic_ms >= kRateWindowMs ||
                counters.monotonic_ms - window_.front().monotonic_ms > kMaximumGapMs)) {
            window_.pop_front();
        }

        HistorySample sample{};
        sample.monotonic_ms = monotonic_ms;
        if (!window_.empty()) {
            if (const auto rate = RateBetween(window_.front(), counters)) {
                sample.received_bytes_per_second =
                    static_cast<float>(rate->received_bytes_per_second);
                sample.sent_bytes_per_second =
                    static_cast<float>(rate->sent_bytes_per_second);
            }
        }
        window_.push_back(counters);

        if (!samples_.empty() && monotonic_ms == samples_.back().monotonic_ms) {
            samples_.back() = sample;
        } else {
            samples_.push_back(sample);
        }
        while (!samples_.empty() &&
               (monotonic_ms - samples_.front().monotonic_ms > kRetainedDurationMs ||
                samples_.size() > kMaxSamples)) {
            samples_.pop_front();
        }
    }

    // The adapter went away. The next counter reading belongs to a different
    // interface, so the difference across the gap would be a number no link
    // ever carried; forgetting the earlier readings is what prevents it.
    void Interrupt() noexcept { window_.clear(); }

    void Clear() noexcept {
        samples_.clear();
        window_.clear();
    }

    [[nodiscard]] const std::deque<HistorySample>& Samples() const noexcept {
        return samples_;
    }

    // The largest rate in either direction over the window, which is what the
    // unit and both curves are scaled by. Zero when nothing has been recorded,
    // which reads as bytes per second and draws flat -- both correct.
    [[nodiscard]] double PeakWithin(const std::uint64_t start,
                                    const std::uint64_t end) const noexcept {
        double peak = 0.0;
        for (auto it = samples_.rbegin(); it != samples_.rend(); ++it) {
            if (it->monotonic_ms < start) break;
            if (it->monotonic_ms > end) continue;
            if (it->received_bytes_per_second &&
                *it->received_bytes_per_second > peak)
                peak = *it->received_bytes_per_second;
            if (it->sent_bytes_per_second && *it->sent_bytes_per_second > peak)
                peak = *it->sent_bytes_per_second;
        }
        return peak;
    }

    [[nodiscard]] const HistorySample* Latest() const noexcept {
        return samples_.empty() ? nullptr : &samples_.back();
    }

private:
    [[nodiscard]] static constexpr bool Continues(const Counters& before,
                                                  const Counters& after) noexcept {
        return after.interface_index == before.interface_index &&
               after.monotonic_ms >= before.monotonic_ms &&
               after.received_bytes >= before.received_bytes &&
               after.sent_bytes >= before.sent_bytes;
    }

    std::deque<HistorySample> samples_;
    // The readings of the last window, oldest first; the front is the base.
    // About six entries at the 200 ms tick.
    std::deque<Counters> window_;
};

}  // namespace gtg::net
