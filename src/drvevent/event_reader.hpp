#pragma once

#include <windows.h>

#include <winevt.h>

#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <vector>

#include "drvevent/watcher.hpp"

// Reading records of the System log, for the listener and the look-up.
namespace gtg::drvevent {

// The longest one read of a query may wait for the service.
inline constexpr DWORD kQueryWaitMs = 2'000;

class EventHandle {
public:
    EventHandle(const WevtApi& api, EVT_HANDLE handle) noexcept : api_(&api), handle_(handle) {}

    ~EventHandle() { Reset(); }

    EventHandle(const EventHandle&) = delete;
    EventHandle& operator=(const EventHandle&) = delete;

    void Reset(EVT_HANDLE handle = nullptr) noexcept {
        if (handle_) (void)api_->close(handle_);
        handle_ = handle;
    }

    [[nodiscard]] EVT_HANDLE get() const noexcept { return handle_; }

    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    const WevtApi* api_;
    EVT_HANDLE handle_;
};

// What the service is asked to match. The same filter with a record number
// reads what an earlier run, or a deaf subscription, did not.
[[nodiscard]] inline std::wstring DriverFilter(const std::optional<std::uint64_t> after) {
    const std::wstring newer = after ? std::format(L" and EventRecordID&gt;{}", *after) : L"";
    return std::format(
        L"<QueryList><Query Id=\"0\" Path=\"System\">"
        L"<Select Path=\"System\">*[System[Provider[@Name='nvlddmkm'] and "
        L"(EventID=13 or EventID=14 or EventID=153){0}]]</Select>"
        L"<Select Path=\"System\">*[System[Provider[@Name='Display'] and EventID=4101{0}]]</Select>"
        L"<Select Path=\"System\">*[System[Provider[@Name='Microsoft-Windows-Kernel-Power'] and "
        L"EventID=41{0}]]</Select>"
        L"</Query></QueryList>",
        newer);
}

[[nodiscard]] inline std::int64_t UnixMs(const ULONGLONG file_time) noexcept {
    constexpr std::int64_t kUnixEpoch = 116'444'736'000'000'000;
    return (static_cast<std::int64_t>(file_time) - kUnixEpoch) / 10'000;
}

// Raw values only: formatting a message would load the driver's own message
// resources while the driver is failing.
class EventReader {
public:
    explicit EventReader(const WevtApi& api) noexcept
        : api_(api),
          system_(api, api.create_render_context(0, nullptr, EvtRenderContextSystem)),
          user_(api, api.create_render_context(0, nullptr, EvtRenderContextUser)) {}

    [[nodiscard]] bool ready() const noexcept { return system_ && user_; }

    [[nodiscard]] bool Read(EVT_HANDLE handle, Event& event) {
        DWORD count = 0;
        if (!Render(system_.get(), handle, count) || count <= EvtSystemEventRecordId) return false;
        const EVT_VARIANT* values = Values();
        if (values[EvtSystemProviderName].Type != EvtVarTypeString) return false;
        event.provider = values[EvtSystemProviderName].StringVal;
        event.id = values[EvtSystemEventID].UInt16Val;
        event.unix_ms = UnixMs(values[EvtSystemTimeCreated].FileTimeVal);
        event.record = values[EvtSystemEventRecordId].UInt64Val;
        event.text.clear();
        event.code.reset();

        // An event whose own values cannot be read still counts as what its
        // number says.
        if (!Render(user_.get(), handle, count)) return true;
        values = Values();
        for (DWORD i = 0; i < count; ++i) {
            if (values[i].Type == EvtVarTypeString && values[i].StringVal) {
                if (!event.text.empty()) event.text += L' ';
                event.text += values[i].StringVal;
            } else if (i == 0) {
                event.code = Number(values[i]);
            }
        }
        return true;
    }

private:
    [[nodiscard]] const EVT_VARIANT* Values() const noexcept {
        return reinterpret_cast<const EVT_VARIANT*>(buffer_.data());
    }

    [[nodiscard]] static std::optional<std::uint64_t> Number(const EVT_VARIANT& value) noexcept {
        switch (value.Type) {
            case EvtVarTypeUInt32:
            case EvtVarTypeHexInt32:
                return value.UInt32Val;
            case EvtVarTypeUInt64:
            case EvtVarTypeHexInt64:
                return value.UInt64Val;
            default:
                return std::nullopt;
        }
    }

    [[nodiscard]] bool Render(EVT_HANDLE context, EVT_HANDLE event, DWORD& count) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            DWORD used = 0;
            if (api_.render(context, event, EvtRenderEventValues,
                            static_cast<DWORD>(buffer_.size()), buffer_.data(), &used, &count)) {
                return true;
            }
            if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || used <= buffer_.size()) return false;
            buffer_.resize(used);
        }
        return false;
    }

    const WevtApi& api_;
    EventHandle system_;
    EventHandle user_;
    // EVT_VARIANT needs 8-byte alignment, which operator new gives.
    std::vector<BYTE> buffer_ = std::vector<BYTE>(8'192);
};

}  // namespace gtg::drvevent
