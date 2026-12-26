#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "mcp/measure.hpp"

// The card as an ordinary program may see it. Only functions that read are
// looked up in nvml.dll: this program has no way to set anything on a card, and
// GTG is asked for that.
namespace gtg::mcp {

struct CardFacts {
    std::string name;
    std::optional<unsigned int> minimum_mw;
    std::optional<unsigned int> maximum_mw;
    std::optional<unsigned int> default_mw;
};

class Card {
public:
    Card() = default;
    virtual ~Card() = default;

    Card(const Card&) = delete;
    Card& operator=(const Card&) = delete;

    [[nodiscard]] virtual CardFacts Facts() = 0;
    [[nodiscard]] virtual CardReading Read() = 0;
    // Millijoules since the driver was loaded. Not part of Read: see
    // Measurement for why it is read as seldom as can be.
    [[nodiscard]] virtual std::optional<std::uint64_t> Energy() = 0;
};

struct OpenedCard {
    std::unique_ptr<Card> card;
    // Why there is none, for the reader.
    std::string problem;
};

// The first NVIDIA card, which is the one GTG protects.
[[nodiscard]] OpenedCard OpenNvidiaCard();

}  // namespace gtg::mcp
