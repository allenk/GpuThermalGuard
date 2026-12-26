#include <windows.h>

#include <atlbase.h>
#include <atlapp.h>

#include <shellapi.h>
#include <gdiplus.h>

#include <cstdint>
#include <cwchar>
#include <format>
#include <string>
#include <utility>

#include "gtg_version.h"
#include "drvevent/monitor.hpp"
#include "service/service_main.hpp"
#include "settings/settings.hpp"
#include "tray/main_dialog.hpp"
#include "logging/logger.hpp"
#include "supervision/supervisor.hpp"
#ifdef GTG_FEATURE_OVERLAY
#include "../overlay/integration/runtime.hpp"
#endif

WTL::CAppModule _Module;

namespace {
struct LoggerLifetime {
    ~LoggerLifetime() { gtg::logging::Shutdown(); }
};

struct GdiplusLifetime {
    GdiplusLifetime() {
        Gdiplus::GdiplusStartupInput input;
        if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) token = 0;
    }
    ~GdiplusLifetime() {
        if (token != 0) Gdiplus::GdiplusShutdown(token);
    }
    ULONG_PTR token{};
};
}

// The supervisor with its ear on the driver. It keeps what it learns where the
// protection worker of the next start reads it.
static int RunSupervised(const wchar_t* executable, const int show_command) {
    gtg::drvevent::MonitorOptions listen;
    listen.api = gtg::drvevent::SystemWevtApi();
    listen.load_mark = [] {
        return gtg::settings::LoadDriverEventMark();
    };
    listen.save_mark = [](const std::uint64_t record) {
        if (!gtg::settings::SaveDriverEventMark(record)) {
            gtg::logging::Warning(L"DRIVER EVENTS could not store the last record read");
        }
    };
    listen.save_reset = [] {
        std::wstring error;
        if (!gtg::settings::SaveDriverResetLatch(true, error)) gtg::logging::Error(error);
    };
    listen.load_reset = [] {
        return gtg::settings::LoadDriverResetLatch();
    };
    listen.load_reviewed = [] {
        return gtg::settings::LoadDriverEventReviewed();
    };
    listen.save_reviewed = [](const std::uint64_t record) {
        if (!gtg::settings::SaveDriverEventReviewed(record)) {
            gtg::logging::Warning(L"DRIVER EVENTS could not store the last record looked into");
        }
    };
    listen.load_program = [] {
        const std::wstring text = gtg::settings::LoadDriverEventProgram();
        const std::size_t bar = text.find(L'|');
        gtg::drvevent::EventProgram program;
        if (bar != std::wstring::npos) {
            program = {std::wcstoull(text.c_str(), nullptr, 10), text.substr(bar + 1)};
        }
        return program;
    };
    listen.save_program = [](const gtg::drvevent::EventProgram& program) {
        if (!gtg::settings::SaveDriverEventProgram(
                std::format(L"{}|{}", program.record, program.name))) {
            gtg::logging::Warning(L"DRIVER EVENTS could not store the program in front");
        }
    };
    listen.alert.program_in_front = &gtg::drvevent::ProgramInFront;
    listen.alert.product = L"GPU Thermal Guard " GTG_VERSION_DISPLAY;
    listen.alert.language = [] {
        return gtg::settings::LoadUiLanguagePreference();
    };

    gtg::drvevent::Monitor monitor(std::move(listen));
    gtg::supervision::SupervisorOptions options;
    options.driver_events = &monitor;
    return gtg::supervision::RunSupervisor(executable, show_command, options);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    int argument_count = 0;
    wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &argument_count);
    const bool parsed = arguments != nullptr;
#ifdef GTG_FEATURE_OVERLAY
    if (parsed && argument_count >= 2 && _wcsicmp(arguments[1], L"--overlay-helper") == 0) {
        const int result = argument_count == 3 ? gtg::overlay::integration::HelperMain(arguments[2]) : ERROR_BAD_ARGUMENTS;
        LocalFree(arguments);
        return result;
    }
#endif
    const bool service_mode = parsed && argument_count >= 2 &&
        _wcsicmp(arguments[1], L"--service") == 0;
    const bool tray_mode = !parsed || argument_count < 2 ||
        _wcsicmp(arguments[1], L"--tray") == 0;
    const bool supervised = parsed && argument_count == 3 &&
        _wcsicmp(arguments[1], L"--supervised") == 0 &&
        gtg::supervision::AttachChild(arguments[2]);
    if (arguments != nullptr) LocalFree(arguments);

    if (!service_mode && !tray_mode && !supervised) {
        MessageBoxW(nullptr, L"Usage: GpuThermalGuard.exe [--tray | --service]",
                    L"GPU Thermal Guard", MB_OK | MB_ICONINFORMATION);
        return ERROR_BAD_ARGUMENTS;
    }

    if (tray_mode) {
        wchar_t executable[32768]{};
        const DWORD length = GetModuleFileNameW(nullptr, executable, 32768);
        if (!length || length >= 32768) return ERROR_INSUFFICIENT_BUFFER;
        return RunSupervised(executable, show_command);
    }

    (void)gtg::logging::Initialize(service_mode ? gtg::logging::Role::Service
                                                : gtg::logging::Role::Tray);
    LoggerLifetime logger_lifetime;
    gtg::logging::Info(service_mode ? L"process started in service mode"
                                    : L"process started in tray mode");
    if (service_mode) return gtg::service::Run();

    GdiplusLifetime gdiplus_lifetime;
    if (gdiplus_lifetime.token == 0) {
        gtg::logging::Warning(L"GDI+ initialization failed; history chart may be unavailable");
    }

    HANDLE single_instance = CreateMutexW(nullptr, FALSE, L"Local\\GpuThermalGuard.Tray.v1");
    if (single_instance == nullptr) return static_cast<int>(GetLastError());
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        gtg::supervision::MarkCleanExit();
        gtg::logging::Info(L"second tray instance requested activation of existing UI");
        const UINT activate = RegisterWindowMessageW(L"GpuThermalGuard.Activate.v1");
        DWORD_PTR ignored = 0;
        (void)SendMessageTimeoutW(HWND_BROADCAST, activate, 0, 0,
            SMTO_ABORTIFHUNG | SMTO_NORMAL, 1'000, &ignored);
        CloseHandle(single_instance);
        return 0;
    }

    WTL::CMessageLoop message_loop;
    if (FAILED(_Module.Init(nullptr, instance))) {
        CloseHandle(single_instance);
        return 1;
    }
    _Module.AddMessageLoop(&message_loop);

    gtg::tray::MainDialog dialog;
    if (dialog.Create(nullptr) == nullptr) {
        _Module.RemoveMessageLoop();
        _Module.Term();
        CloseHandle(single_instance);
        return 2;
    }
    message_loop.AddMessageFilter(&dialog);
    dialog.ShowWindow(show_command == SW_HIDE ? SW_SHOWNORMAL : show_command);
    const int result = message_loop.Run();

    message_loop.RemoveMessageFilter(&dialog);
    _Module.RemoveMessageLoop();
    _Module.Term();
    CloseHandle(single_instance);
    return result;
}
