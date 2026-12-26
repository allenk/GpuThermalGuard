#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Addresses for updating from another GTG on the local network: the source a
// machine names (http://<IPv4>[:port]) and the allow list of the machine that
// serves. Only IPv4 literals in the private ranges: a name would need DNS, and
// a public address would carry an internal convenience onto the internet. The
// pin, not the address, is what makes the files trustworthy; the address only
// says where to ask. Pure, so every edge can be pinned by a test.
namespace gtg::update {

// The TCP port a GTG serves its build on when none is configured.
inline constexpr std::uint16_t kServePort = 29481;

// An IPv4 address in host byte order.
using Ipv4 = std::uint32_t;

// Dotted decimal, four parts of 0-255, no leading zeros (an "010" would mean
// eight to some parsers and ten to others), nothing else.
[[nodiscard]] constexpr std::optional<Ipv4> ParseIpv4(const std::wstring_view text) noexcept {
    Ipv4 value = 0;
    std::size_t at = 0;
    for (int part = 0; part < 4; ++part) {
        if (part > 0) {
            if (at >= text.size() || text[at] != L'.') return std::nullopt;
            ++at;
        }
        const std::size_t begin = at;
        std::uint32_t number = 0;
        while (at < text.size() && text[at] >= L'0' && text[at] <= L'9' && at - begin < 3) {
            number = number * 10 + static_cast<std::uint32_t>(text[at] - L'0');
            ++at;
        }
        const std::size_t digits = at - begin;
        if (digits == 0 || number > 255 || (digits > 1 && text[begin] == L'0')) {
            return std::nullopt;
        }
        value = (value << 8) | number;
    }
    if (at != text.size()) return std::nullopt;
    return value;
}

[[nodiscard]] inline std::wstring FormatIpv4(const Ipv4 address) {
    return std::to_wstring(address >> 24) + L"." + std::to_wstring((address >> 16) & 0xFF) + L"." +
           std::to_wstring((address >> 8) & 0xFF) + L"." + std::to_wstring(address & 0xFF);
}

struct Ipv4Range {
    // The first address, with every bit past the prefix clear.
    Ipv4 network{};
    int prefix{32};

    friend bool operator==(const Ipv4Range&, const Ipv4Range&) = default;
};

[[nodiscard]] constexpr Ipv4 PrefixMask(const int prefix) noexcept {
    return prefix <= 0 ? 0 : prefix >= 32 ? 0xFFFFFFFFu : ~((1u << (32 - prefix)) - 1);
}

[[nodiscard]] constexpr bool Contains(const Ipv4Range& range, const Ipv4 address) noexcept {
    return (address & PrefixMask(range.prefix)) == range.network;
}

// 10.0.0.0/8, 172.16.0.0/12 and 192.168.0.0/16 (RFC 1918).
inline constexpr Ipv4Range kPrivateRanges[] = {
    {0x0A000000u, 8},
    {0xAC100000u, 12},
    {0xC0A80000u, 16},
};

[[nodiscard]] constexpr bool IsPrivateIpv4(const Ipv4 address) noexcept {
    for (const Ipv4Range& range : kPrivateRanges) {
        if (Contains(range, address)) return true;
    }
    return false;
}

// A whole range inside one private range: 192.168.0.0/24 is, 192.0.0.0/8 is
// not, though its first address would be.
[[nodiscard]] constexpr bool IsPrivateRange(const Ipv4Range& range) noexcept {
    for (const Ipv4Range& block : kPrivateRanges) {
        if (range.prefix >= block.prefix && Contains(block, range.network)) return true;
    }
    return false;
}

// A decimal of 1-5 digits, no leading zero, at most `limit`.
[[nodiscard]] constexpr std::optional<std::uint32_t> ParseSmallNumber(
    const std::wstring_view text, const std::uint32_t limit) noexcept {
    if (text.empty() || text.size() > 5 || (text.size() > 1 && text.front() == L'0')) {
        return std::nullopt;
    }
    std::uint32_t value = 0;
    for (const wchar_t c : text) {
        if (c < L'0' || c > L'9') return std::nullopt;
        value = value * 10 + static_cast<std::uint32_t>(c - L'0');
    }
    if (value > limit) return std::nullopt;
    return value;
}

struct HostAddress {
    Ipv4 address{};
    std::uint16_t port{kServePort};

    friend bool operator==(const HostAddress&, const HostAddress&) = default;
};

// "http://" (any case), a private IPv4 literal, an optional port of 1-65535,
// and at most one trailing '/'. No name, no https, no path, no query, no user.
[[nodiscard]] constexpr std::optional<HostAddress> ParseHostSource(
    std::wstring_view text) noexcept {
    constexpr std::wstring_view kScheme = L"http://";
    if (text.size() <= kScheme.size()) return std::nullopt;
    for (std::size_t i = 0; i < kScheme.size(); ++i) {
        const wchar_t c = text[i] >= L'A' && text[i] <= L'Z'
                              ? static_cast<wchar_t>(text[i] - L'A' + L'a')
                              : text[i];
        if (c != kScheme[i]) return std::nullopt;
    }
    text.remove_prefix(kScheme.size());
    if (!text.empty() && text.back() == L'/') text.remove_suffix(1);
    HostAddress host;
    const std::size_t colon = text.find(L':');
    if (colon != std::wstring_view::npos) {
        const auto port = ParseSmallNumber(text.substr(colon + 1), 65535);
        if (!port || *port == 0) return std::nullopt;
        host.port = static_cast<std::uint16_t>(*port);
        text = text.substr(0, colon);
    }
    const auto address = ParseIpv4(text);
    if (!address || !IsPrivateIpv4(*address)) return std::nullopt;
    host.address = *address;
    return host;
}

// The form a source is stored in: http://a.b.c.d, with the port only when it
// is not the default.
[[nodiscard]] inline std::wstring FormatHostSource(const HostAddress& host) {
    std::wstring text = L"http://" + FormatIpv4(host.address);
    if (host.port != kServePort) text += L":" + std::to_wstring(host.port);
    return text;
}

// One allow-list entry: an address, or a range as address/prefix. The address
// of a range may be any address in it ("192.168.0.57/24" is 192.168.0.0/24),
// as people write it. Private ranges only.
[[nodiscard]] constexpr std::optional<Ipv4Range> ParseAllowEntry(
    const std::wstring_view text) noexcept {
    const std::size_t slash = text.find(L'/');
    const auto address = ParseIpv4(text.substr(0, slash));
    if (!address) return std::nullopt;
    Ipv4Range range{*address, 32};
    if (slash != std::wstring_view::npos) {
        const auto prefix = ParseSmallNumber(text.substr(slash + 1), 32);
        if (!prefix) return std::nullopt;
        range.prefix = static_cast<int>(*prefix);
        range.network = *address & PrefixMask(range.prefix);
    }
    if (!IsPrivateRange(range)) return std::nullopt;
    return range;
}

[[nodiscard]] inline std::wstring FormatAllowEntry(const Ipv4Range& range) {
    std::wstring text = FormatIpv4(range.network);
    if (range.prefix != 32) text += L"/" + std::to_wstring(range.prefix);
    return text;
}

[[nodiscard]] constexpr bool Allows(const std::vector<Ipv4Range>& list,
                                    const Ipv4 address) noexcept {
    for (const Ipv4Range& range : list) {
        if (Contains(range, address)) return true;
    }
    return false;
}

struct AllowList {
    std::vector<Ipv4Range> ranges;
    // The first entry that is not a private address or range; empty when all
    // of them are.
    std::wstring refused;
};

// Entries separated by spaces, commas, semicolons or line breaks, as typed or
// as stored one per string. Duplicates are kept once.
[[nodiscard]] inline AllowList ParseAllowList(const std::wstring_view text) {
    AllowList list;
    std::size_t at = 0;
    while (at < text.size()) {
        const auto separator = [](const wchar_t c) {
            return c == L' ' || c == L',' || c == L';' || c == L'\t' || c == L'\r' || c == L'\n';
        };
        while (at < text.size() && separator(text[at]))
            ++at;
        const std::size_t begin = at;
        while (at < text.size() && !separator(text[at]))
            ++at;
        if (at == begin) break;
        const std::wstring_view entry = text.substr(begin, at - begin);
        const auto range = ParseAllowEntry(entry);
        if (!range) {
            if (list.refused.empty()) list.refused = std::wstring(entry);
            continue;
        }
        bool seen = false;
        for (const Ipv4Range& kept : list.ranges)
            seen = seen || kept == *range;
        if (!seen) list.ranges.push_back(*range);
    }
    return list;
}

[[nodiscard]] inline std::wstring FormatAllowList(const std::vector<Ipv4Range>& ranges) {
    std::wstring text;
    for (const Ipv4Range& range : ranges) {
        if (!text.empty()) text += L", ";
        text += FormatAllowEntry(range);
    }
    return text;
}

}  // namespace gtg::update
