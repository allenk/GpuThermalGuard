#pragma once

// The payload of Microsoft-Windows-DXGI Present Start (42), version 0: the swap
// chain's address, then the Present flags. DXGI writes this event inside the
// presenting program, so the address is as wide as that program's pointers:
// 4 bytes in a 32-bit program, whose events carry EVENT_HEADER_FLAG_32_BIT_HEADER,
// and 8 otherwise. Read as 8 bytes, a 32-bit program's flags become the high half
// of the address and its sync interval becomes the flags, so a vsynced present
// reads as DXGI_PRESENT_TEST and is never counted.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace gtg::fps {

struct PresentStart {
    std::uint64_t surface{};
    std::uint32_t flags{};
};

[[nodiscard]] inline std::optional<PresentStart> ReadPresentStart(const void* const payload,
                                                                  const std::size_t size,
                                                                  const bool pointer_32) noexcept {
    const std::size_t pointer = pointer_32 ? sizeof(std::uint32_t) : sizeof(std::uint64_t);
    if (payload == nullptr || size < pointer + sizeof(std::uint32_t)) return std::nullopt;
    const auto* bytes = static_cast<const std::uint8_t*>(payload);
    PresentStart start;
    if (pointer_32) {
        std::uint32_t address{};
        std::memcpy(&address, bytes, sizeof(address));
        start.surface = address;
    } else {
        std::memcpy(&start.surface, bytes, sizeof(start.surface));
    }
    std::memcpy(&start.flags, bytes + pointer, sizeof(start.flags));
    return start;
}

}  // namespace gtg::fps
