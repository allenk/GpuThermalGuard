#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// What an event in the Windows System log says about the GPU driver.
namespace gtg::drvevent {

enum class Kind : std::uint8_t {
    None,
    Error,  // the driver reported a GPU error; it has not reset
    Reset,  // the driver was reset, or the machine stopped because it could not be
};

struct Event {
    std::uint64_t record{};   // the log's own number for it
    std::int64_t unix_ms{};   // when it was written
    std::wstring provider;
    unsigned int id{};
    std::wstring text;        // the event's own strings, joined by a space
    std::optional<std::uint64_t> code;  // its first number, if it begins with one
};

inline constexpr std::wstring_view kNvidiaDriver = L"nvlddmkm";
inline constexpr std::wstring_view kDisplay = L"Display";
inline constexpr std::wstring_view kKernelPower = L"Microsoft-Windows-Kernel-Power";

// VIDEO_TDR_FAILURE. 0x133 (DPC watchdog) and 0x9F (driver power state) are
// other drivers' failures as often as not, and say nothing about the GPU.
inline constexpr std::uint64_t kVideoTdrFailure = 0x116;

// The driver writes "TDR occurred" with different words around it, and has
// changed its spacing before.
[[nodiscard]] inline bool SaysTdrOccurred(const std::wstring_view text) {
    constexpr std::wstring_view kWanted = L"tdroccurred";
    std::wstring letters;
    letters.reserve(text.size());

    for (const wchar_t c : text) {
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') continue;
        letters.push_back(c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c - L'A' + L'a') : c);
    }
    return letters.find(kWanted) != std::wstring::npos;
}

[[nodiscard]] inline Kind Classify(const Event& event) {
    if (event.provider == kNvidiaDriver) {
        if (event.id == 153) return SaysTdrOccurred(event.text) ? Kind::Reset : Kind::Error;
        return event.id == 13 || event.id == 14 ? Kind::Error : Kind::None;
    }
    if (event.provider == kDisplay) return event.id == 4101 ? Kind::Reset : Kind::None;
    if (event.provider == kKernelPower) {
        return event.id == 41 && event.code == kVideoTdrFailure ? Kind::Reset : Kind::None;
    }
    return Kind::None;
}

// Written after a restart, about the session that ended.
[[nodiscard]] inline bool IsAboutLastSession(const Event& event) {
    return event.provider == kKernelPower;
}

}  // namespace gtg::drvevent
