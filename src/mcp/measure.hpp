#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "agent/json_out.hpp"

// What a card did over a while, from readings taken along the way.
namespace gtg::mcp {

struct CardReading {
    std::optional<unsigned int> power_mw;
    std::optional<unsigned int> limit_mw;
    std::optional<int> temperature_c;
    std::optional<unsigned int> load_percent;
    std::optional<unsigned int> graphics_mhz;
    std::optional<unsigned int> memory_mhz;

    // Why the clocks are not higher; none of the three when nothing holds them.
    struct HeldDown {
        bool by_power_cap{};
        bool by_heat{};
        bool by_hardware{};
    };

    std::optional<HeldDown> held_down;

    // A card whose driver has gone answers nothing at all.
    [[nodiscard]] bool Answered() const noexcept { return power_mw || temperature_c; }
};

// The card's energy counter is given once for the start and once for the end,
// and must not be read in between: every read makes it count more. At an idle
// 17 W it came to 20 W when read ten times a second, and to 40 W at 250.
class Measurement {
public:
    explicit Measurement(const std::optional<std::uint64_t> energy_at_start_mj)
        : energy_at_start_mj_(energy_at_start_mj) {}

    void Add(const double seconds, const CardReading& reading) {
        if (count_ == 0) {
            first_at_ = seconds;
            first_ = reading;
        } else if (last_.power_mw && reading.power_mw) {
            sampled_joules_ +=
                (*last_.power_mw + *reading.power_mw) / 2'000.0 * (seconds - last_at_);
        }
        last_at_ = seconds;
        last_ = reading;
        ++count_;

        power_.Add(reading.power_mw);
        limit_.Add(reading.limit_mw);
        temperature_.Add(reading.temperature_c);
        load_.Add(reading.load_percent);
        graphics_.Add(reading.graphics_mhz);
        memory_.Add(reading.memory_mhz);
        if (reading.held_down) {
            ++reasons_;
            power_cap_ += reading.held_down->by_power_cap ? 1 : 0;
            heat_ += reading.held_down->by_heat ? 1 : 0;
            hardware_ += reading.held_down->by_hardware ? 1 : 0;
        }
    }

    [[nodiscard]] double Seconds() const noexcept { return last_at_ - first_at_; }

    [[nodiscard]] std::string Json(const std::optional<std::uint64_t> energy_at_end_mj) const {
        // The card's own counter is what it used; samples are what was seen.
        const bool counted =
            energy_at_start_mj_ && energy_at_end_mj && *energy_at_end_mj >= *energy_at_start_mj_;
        const std::optional<double> joules =
            counted ? std::optional<double>((*energy_at_end_mj - *energy_at_start_mj_) / 1'000.0)
            : power_.count > 1 ? std::optional<double>(sampled_joules_)
                               : std::nullopt;
        const double seconds = Seconds();

        std::string out;
        agent::json::Object root(out);
        root.Number("seconds", seconds);
        root.Integer("readings", static_cast<std::int64_t>(count_));
        root.Number("energy_j", joules);
        root.Text("energy_from", counted ? "card_counter" : "sampled_power");
        root.Number("average_power_w", joules && seconds > 0.0
                                           ? std::optional<double>(*joules / seconds)
                                           : power_.Mean(1'000.0));
        // Close to the one above, unless another program reads the counter often.
        root.Number("sampled_average_power_w", power_.Mean(1'000.0));
        root.Number("peak_power_w", power_.Highest(1'000.0));
        // Both ends, so a limit changed in the middle shows.
        root.Number("lowest_power_limit_w", limit_.Lowest(1'000.0));
        root.Number("highest_power_limit_w", limit_.Highest(1'000.0));
        root.Number("temperature_at_start_c", Whole(first_.temperature_c));
        root.Number("temperature_at_end_c", Whole(last_.temperature_c));
        root.Number("peak_temperature_c", temperature_.Highest());
        root.Number("average_gpu_load_percent", load_.Mean());
        root.Number("average_graphics_clock_mhz", graphics_.Mean());
        root.Number("lowest_graphics_clock_mhz", graphics_.Lowest());
        root.Number("highest_graphics_clock_mhz", graphics_.Highest());
        root.Number("average_memory_clock_mhz", memory_.Mean());

        agent::json::Object held(root.Key("time_clocks_were_held_down"));
        held.Number("by_power_cap_percent", Share(power_cap_));
        held.Number("by_heat_percent", Share(heat_));
        held.Number("by_hardware_percent", Share(hardware_));
        held.Close();
        root.Close();
        return out;
    }

private:
    struct Series {
        std::size_t count{};
        double sum{};
        double lowest{};
        double highest{};

        template <typename Value>
        void Add(const std::optional<Value> value) {
            if (!value) return;
            const auto number = static_cast<double>(*value);
            lowest = count == 0 ? number : (std::min)(lowest, number);
            highest = count == 0 ? number : (std::max)(highest, number);
            sum += number;
            ++count;
        }

        [[nodiscard]] std::optional<double> Mean(const double unit = 1.0) const {
            return Known(sum / static_cast<double>((std::max)(count, std::size_t{1})), unit);
        }

        [[nodiscard]] std::optional<double> Lowest(const double unit = 1.0) const {
            return Known(lowest, unit);
        }

        [[nodiscard]] std::optional<double> Highest(const double unit = 1.0) const {
            return Known(highest, unit);
        }

    private:
        [[nodiscard]] std::optional<double> Known(const double value, const double unit) const {
            return count == 0 ? std::nullopt : std::optional<double>(value / unit);
        }
    };

    [[nodiscard]] static std::optional<double> Whole(const std::optional<int> value) {
        return value ? std::optional<double>(*value) : std::nullopt;
    }

    [[nodiscard]] std::optional<double> Share(const std::size_t held) const {
        if (reasons_ == 0) return std::nullopt;
        return 100.0 * static_cast<double>(held) / static_cast<double>(reasons_);
    }

    std::optional<std::uint64_t> energy_at_start_mj_;
    std::size_t count_{};
    double first_at_{};
    double last_at_{};
    CardReading first_;
    CardReading last_;
    double sampled_joules_{};
    Series power_;
    Series limit_;
    Series temperature_;
    Series load_;
    Series graphics_;
    Series memory_;
    std::size_t reasons_{};
    std::size_t power_cap_{};
    std::size_t heat_{};
    std::size_t hardware_{};
};

}  // namespace gtg::mcp
