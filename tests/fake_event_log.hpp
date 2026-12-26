#pragma once

#include <windows.h>

#include <winevt.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "drvevent/watcher.hpp"

// A System log of the test's own behind the Event Log functions GTG calls. It
// keeps the habits of the real one that matter: a subscription is signalled
// only after it has once been read down to its end, a query sees what the log
// held when it was made, and both give only the providers and times they name.
namespace fake_log {

struct Record {
    std::uint64_t number{};
    std::int64_t unix_ms{};
    std::wstring provider;
    unsigned int id{};
    std::wstring device;
    std::wstring text;
    std::optional<std::uint32_t> code;
    bool matches{true};   // the filter lets it through
    bool large{false};    // its values need more room than the first buffer has
};

struct Log {
    std::mutex mutex;
    std::deque<Record> records;
    std::uint64_t next_number{1};
    HANDLE signal{};
    bool primed{};
    bool deaf{};                  // stops signalling, as a dead subscription does
    std::size_t delivered{};      // how far the subscription has read
    DWORD fail_subscribe{};       // the next subscriptions fail with this
    DWORD end_subscription{};     // the next read of the subscription fails with this
    std::optional<Record> as_it_subscribes;  // written just after the next one is made
    int subscriptions{};
    int open_handles{};
    std::wstring listened;               // what the subscription asked for
    std::vector<std::wstring> queries;   // every query made, in order
    DWORD fail_query{};                  // queries fail with this
    DWORD query_ms{};                    // each read of a query takes this long
};

inline Log& TheLog() {
    static Log log;
    return log;
}

inline void Reset() {
    Log& log = TheLog();
    std::scoped_lock lock(log.mutex);
    log.records.clear();
    log.next_number = 1;
    log.signal = nullptr;
    log.primed = log.deaf = false;
    log.delivered = 0;
    log.fail_subscribe = log.end_subscription = 0;
    log.as_it_subscribes.reset();
    log.subscriptions = 0;
    log.open_handles = 0;
    log.listened.clear();
    log.queries.clear();
    log.fail_query = log.query_ms = 0;
}

// Whether a query's own words let a record through: the provider by name, and
// the time where one is given.
inline bool Asked(const std::wstring& query, const Record& record) {
    if (query.find(L"'" + record.provider + L"'") == std::wstring::npos) return false;
    const auto written = [&] {
        const std::int64_t ticks = record.unix_ms * 10'000 + 116'444'736'000'000'000;
        const FILETIME file{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
        SYSTEMTIME at{};
        FileTimeToSystemTime(&file, &at);
        wchar_t text[40]{};
        swprintf_s(text, L"%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", at.wYear, at.wMonth, at.wDay,
                   at.wHour, at.wMinute, at.wSecond, at.wMilliseconds);
        return std::wstring(text);
    }();
    const auto bound = [&](const wchar_t* name) {
        const auto at = query.find(name);
        return at == std::wstring::npos ? written : query.substr(at + std::wcslen(name), 24);
    };
    return bound(L"@SystemTime>='") <= written && written <= bound(L"@SystemTime<='");
}

inline std::uint64_t Write(Record record) {
    Log& log = TheLog();
    std::scoped_lock lock(log.mutex);
    if (record.number == 0) record.number = log.next_number;
    log.next_number = record.number + 1;
    log.records.push_back(std::move(record));
    const Record& written = log.records.back();
    if (log.signal && log.primed && !log.deaf && written.matches && Asked(log.listened, written)) {
        SetEvent(log.signal);
    }
    return log.next_number - 1;
}

enum class HandleKind { Subscription, Query, Event, SystemContext, UserContext };

struct FakeHandle {
    HandleKind kind{};
    std::vector<std::size_t> rows;  // a query's results
    std::size_t next{};
    Record record;                  // an event's own copy
};

inline EVT_HANDLE Make(FakeHandle handle) {
    ++TheLog().open_handles;
    return new FakeHandle(std::move(handle));
}

inline EVT_HANDLE WINAPI Subscribe(EVT_HANDLE, HANDLE signal, LPCWSTR, LPCWSTR query, EVT_HANDLE,
                                   PVOID, EVT_SUBSCRIBE_CALLBACK, DWORD) {
    Log& log = TheLog();
    std::scoped_lock lock(log.mutex);
    ++log.subscriptions;
    if (log.fail_subscribe != 0) {
        SetLastError(log.fail_subscribe);
        return nullptr;
    }
    log.signal = signal;
    log.listened = query;
    log.primed = false;
    log.deaf = false;
    log.delivered = log.records.size();
    if (log.as_it_subscribes) {
        log.records.push_back(*std::exchange(log.as_it_subscribes, std::nullopt));
        log.records.back().number = log.next_number++;
    }
    return Make({HandleKind::Subscription, {}, 0, {}});
}

inline EVT_HANDLE WINAPI Query(EVT_HANDLE, LPCWSTR, LPCWSTR query, DWORD flags) {
    Log& log = TheLog();
    std::scoped_lock lock(log.mutex);
    const std::wstring text(query);
    log.queries.push_back(text);
    if (log.fail_query != 0) {
        SetLastError(log.fail_query);
        return nullptr;
    }
    const bool everything = text == L"*";
    std::uint64_t after = 0;
    constexpr wchar_t kNewer[] = L"EventRecordID&gt;";
    if (const auto at = text.find(kNewer); at != std::wstring::npos) {
        after = std::wcstoull(text.c_str() + at + std::size(kNewer) - 1, nullptr, 10);
    }

    FakeHandle handle{HandleKind::Query, {}, 0, {}};
    for (std::size_t i = 0; i < log.records.size(); ++i) {
        const Record& record = log.records[i];
        if (everything || (record.matches && record.number > after && Asked(text, record))) {
            handle.rows.push_back(i);
        }
    }
    if (flags & EvtQueryReverseDirection) std::reverse(handle.rows.begin(), handle.rows.end());
    return Make(std::move(handle));
}

inline BOOL WINAPI Next(EVT_HANDLE source, DWORD size, PEVT_HANDLE events, DWORD, DWORD,
                        PDWORD returned) {
    Log& log = TheLog();
    auto* handle = static_cast<FakeHandle*>(source);
    if (handle->kind == HandleKind::Query) {
        DWORD wait = 0;
        {
            std::scoped_lock lock(log.mutex);
            wait = log.query_ms;
        }
        if (wait > 0) Sleep(wait);
    }
    std::scoped_lock lock(log.mutex);
    *returned = 0;
    if (handle->kind == HandleKind::Subscription) {
        if (log.end_subscription != 0) {
            SetLastError(std::exchange(log.end_subscription, 0));
            return FALSE;
        }
        while (*returned < size && log.delivered < log.records.size()) {
            const Record& record = log.records[log.delivered++];
            if (record.matches && Asked(log.listened, record)) {
                events[(*returned)++] = Make({HandleKind::Event, {}, 0, record});
            }
        }
        if (*returned == 0) log.primed = true;
    } else {
        while (*returned < size && handle->next < handle->rows.size()) {
            events[(*returned)++] =
                Make({HandleKind::Event, {}, 0, log.records[handle->rows[handle->next++]]});
        }
    }
    if (*returned == 0) SetLastError(ERROR_NO_MORE_ITEMS);
    return *returned > 0;
}

inline EVT_HANDLE WINAPI CreateRenderContext(DWORD, LPCWSTR*, DWORD flags) {
    std::scoped_lock lock(TheLog().mutex);
    return Make(
        {flags == EvtRenderContextSystem ? HandleKind::SystemContext : HandleKind::UserContext,
         {},
         0,
         {}});
}

inline BOOL WINAPI Render(EVT_HANDLE context, EVT_HANDLE event, DWORD, DWORD size, PVOID buffer,
                          PDWORD used, PDWORD count) {
    const Record& record = static_cast<FakeHandle*>(event)->record;
    const bool system = static_cast<FakeHandle*>(context)->kind == HandleKind::SystemContext;
    *count = system ? static_cast<DWORD>(EvtSystemPropertyIdEND) : 3;
    *used = *count * sizeof(EVT_VARIANT) + (record.large && !system ? 40'000 : 0);
    if (size < *used) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    auto* values = static_cast<EVT_VARIANT*>(buffer);
    std::memset(values, 0, *count * sizeof(EVT_VARIANT));
    const auto text = [](EVT_VARIANT& value, const std::wstring& words) {
        value.Type = EvtVarTypeString;
        value.StringVal = words.c_str();
    };

    if (system) {
        text(values[EvtSystemProviderName], record.provider);
        values[EvtSystemEventID].Type = EvtVarTypeUInt16;
        values[EvtSystemEventID].UInt16Val = static_cast<UINT16>(record.id);
        values[EvtSystemTimeCreated].Type = EvtVarTypeFileTime;
        values[EvtSystemTimeCreated].FileTimeVal =
            static_cast<ULONGLONG>(record.unix_ms * 10'000 + 116'444'736'000'000'000);
        values[EvtSystemEventRecordId].Type = EvtVarTypeUInt64;
        values[EvtSystemEventRecordId].UInt64Val = record.number;
        return TRUE;
    }
    if (record.code) {
        values[0].Type = EvtVarTypeUInt32;
        values[0].UInt32Val = *record.code;
    } else {
        text(values[0], record.device);
    }
    text(values[1], record.text);
    values[2].Type = EvtVarTypeBinary;
    return TRUE;
}

inline BOOL WINAPI Close(EVT_HANDLE handle) {
    std::scoped_lock lock(TheLog().mutex);
    --TheLog().open_handles;
    delete static_cast<FakeHandle*>(handle);
    return TRUE;
}

inline const gtg::drvevent::WevtApi* Api() {
    static const gtg::drvevent::WevtApi api{&Subscribe,           &Query, &Next, &Render,
                                            &CreateRenderContext, &Close};
    return &api;
}

// The driver's own words, as this machine's log recorded them on 2026-12-10
// and 2026-12-24.
struct Sample {
    unsigned int id;
    const wchar_t* text;
    bool reset;
};

inline constexpr Sample kSamples[]{
    {153, L"UCodeReset TDR occurred on GPUID:100", true},
    {153, L"UCodeReset TDR occurred on GPUID:100", true},
    {153, L"GpuRcReset TDR occurred on GPUID:100", true},
    {153, L"GpuRcReset TDR occurred on GPUID:100", true},
    {153, L"UCodeReset TDR occurred on GPUID:100", true},
    {153, L"Error occurred on GPUID: 100", false},
    {153, L"UCodeReset TDR occurred on GPUID:100", true},
    {153, L"Error occurred on GPUID: 100", false},
    {13, L"Graphics SM Warp Exception on (GPC 0, TPC 0, SM 0): MMU NACK Errors", false},
    {13, L"Graphics SM Global Exception on (GPC 0, TPC 0, SM 0): Multiple Warp Errors", false},
    {153, L"Error occurred on GPUID: 100", false},
    {153, L"Error occurred on GPUID: 100", false},
    {153, L"Error occurred on GPUID: 100", false},
    {153, L"Error occurred on GPUID: 100", false},
    {153, L"Error occurred on GPUID: 100", false},
};

inline Record Driver(const unsigned int id, const wchar_t* text, const std::int64_t unix_ms) {
    return {0, unix_ms, L"nvlddmkm", id, L"\\Device\\Video3", text, std::nullopt, true, false};
}

// What Windows writes as it starts again after a crash with this code.
inline Record Crash(const std::int64_t unix_ms, const std::uint32_t code = 0x116) {
    return {0, unix_ms, L"Microsoft-Windows-Kernel-Power", 41, L"", L"", code, true, false};
}

inline Record Hardware(const std::int64_t unix_ms) {
    return {0, unix_ms, L"Microsoft-Windows-WHEA-Logger", 17, L"", L"", std::nullopt, true, false};
}

// The Event Log service's own first record of a start.
inline Record Start(const std::int64_t unix_ms) {
    return {0, unix_ms, L"EventLog", 6005, L"", L"", std::nullopt, true, false};
}

}  // namespace fake_log
