cmake_minimum_required(VERSION 3.24)

# GTG_VERSION lives there; see its header for why it is not written here.
include("${CMAKE_CURRENT_LIST_DIR}/version.cmake")
project(GpuThermalGuard VERSION ${GTG_VERSION} LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "GpuThermalGuard currently supports Windows only")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(GTG_OSD_CLICK_THROUGH
    "Allow pointer input to pass through the OSD body (the top drag strip remains interactive)"
    OFF
)
option(GTG_BUILD_INTERACTIVE_SMOKE
    "Build local HWND smoke tests (requires an interactive desktop)"
    OFF
)

add_library(gtg_build_options INTERFACE)
target_compile_definitions(gtg_build_options INTERFACE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
)
target_compile_options(gtg_build_options INTERFACE
    /W4
    /permissive-
    /Zc:__cplusplus
    /utf-8
    /EHsc
)

add_library(wtl INTERFACE)
target_include_directories(wtl SYSTEM INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/wtl/Include"
)

add_library(nvml_headers INTERFACE)
target_include_directories(nvml_headers SYSTEM INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvml/include"
)

add_library(gtg_core STATIC
    src/core/protection.cpp
    src/core/protection.hpp
    src/core/restore_policy.hpp
    src/core/settings_check.hpp
    src/core/trial.hpp
    src/core/working_power_apply.hpp
    src/logging/deferred_queue.hpp
    src/timing/protection_thread_policy.hpp
    src/timing/protection_timing.hpp
)
target_include_directories(gtg_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(gtg_core PUBLIC gtg_build_options)

add_library(gtg_nvml STATIC
    src/nvml/nvml_loader.cpp
    src/nvml/nvml_loader.hpp
)
target_include_directories(gtg_nvml PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(gtg_nvml PUBLIC gtg_build_options nvml_headers)

add_library(gtg_telemetry STATIC
    src/telemetry/telemetry_history.cpp
    src/telemetry/telemetry_history.hpp
    src/telemetry/telemetry_freshness.hpp
    src/sysmem/host_memory.hpp
    src/sysmem/reclaim.hpp
)
target_include_directories(gtg_telemetry PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(gtg_telemetry PUBLIC gtg_build_options)

add_library(gtg_snapshot STATIC
    src/snapshot/ui_snapshot.cpp
    src/snapshot/ui_snapshot.hpp
)
target_include_directories(gtg_snapshot PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(gtg_snapshot PUBLIC gtg_build_options gdiplus shell32)

add_executable(GpuThermalGuardProbe
    src/probe_main.cpp
    src/logging/logger.cpp
)
target_link_libraries(GpuThermalGuardProbe PRIVATE gtg_nvml gtg_build_options)

# The version is declared once, in version.cmake, and written out from there
# into everything that needs it. Nothing below is hand-edited.
set(GTG_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/src/resources/gtg_version.h.in"
               "${GTG_GENERATED_DIR}/gtg_version.h" @ONLY)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/src/resources/GpuThermalGuard.manifest.in"
               "${GTG_GENERATED_DIR}/GpuThermalGuard.manifest" @ONLY)

add_executable(GpuThermalGuard WIN32
    src/app_main.cpp
    # iphlpapi is resolved at run time, so nothing is added to the link line.
    src/net/action.hpp
    src/net/estats_win32.cpp
    src/net/estats_win32.hpp
    src/net/history.hpp
    src/net/throughput.hpp
    src/net/verdict.hpp
    src/net/throughput_win32.cpp
    src/net/throughput_win32.hpp
    src/supervision/driver_events.hpp
    src/supervision/safe_power.hpp
    src/supervision/supervisor.cpp
    # The driver's own reports of a reset, and the alert. wevtapi is resolved at
    # run time, so nothing is added to the link line.
    src/drvevent/alert_text.hpp
    src/drvevent/alert_window.cpp
    src/drvevent/alert_window.hpp
    src/drvevent/classify.hpp
    src/drvevent/episode.hpp
    src/drvevent/event_reader.hpp
    src/drvevent/hints.hpp
    src/drvevent/lookup.cpp
    src/drvevent/lookup.hpp
    src/drvevent/monitor.cpp
    src/drvevent/monitor.hpp
    src/drvevent/viewer_command.hpp
    src/drvevent/watcher.cpp
    src/drvevent/watcher.hpp
    src/service/service_main.cpp
    src/service/service_main.hpp
    src/settings/settings.cpp
    src/settings/settings.hpp
    src/ipc/client.cpp
    src/ipc/client.hpp
    src/ipc/protocol.hpp
    src/logging/logger.cpp
    src/logging/logger.hpp
    src/protection/local_protection_worker.cpp
    src/protection/local_protection_worker.hpp
    src/tray/grey_icon.cpp
    src/tray/grey_icon.hpp
    src/tray/history_chart.cpp
    src/tray/history_chart.hpp
    src/tray/main_dialog.cpp
    src/tray/main_dialog.hpp
    src/tray/ui_theme.cpp
    src/tray/ui_theme.hpp
    src/tray/osd_overlay.cpp
    src/tray/osd_overlay.hpp
    src/fps/fps_rate.hpp
    src/fps/dxgi_event.hpp
    src/fps/dxgi_observer.cpp
    src/fps/dxgi_observer.hpp
    src/sysmem/host_memory.hpp
    src/sysmem/reclaim.hpp
    src/sysmem/reclaim_win32.hpp
    src/sysmem/reclaim_nt.hpp
    # pdh, version and dxgi are resolved at run time, so nothing is added to
    # the link line; K32EnumProcesses, the process list and the process queries
    # are kernel32.
    src/topapp/alert_rule.hpp
    src/topapp/app_name.hpp
    src/topapp/board.hpp
    src/topapp/cpu_ledger.hpp
    src/topapp/details.hpp
    src/topapp/leader.hpp
    src/topapp/marquee.hpp
    src/topapp/pdh_instance.hpp
    src/topapp/network_meter.cpp
    src/topapp/network_meter.hpp
    src/topapp/sampler.cpp
    src/topapp/sampler.hpp
    src/topapp/system_process.hpp
    # ntdll's NtQueryInformationProcess is resolved at run time.
    src/topapp/working_directory.cpp
    src/topapp/working_directory.hpp
    # Hosts: ws2_32, bcrypt and crypt32 are resolved at run time, and only
    # while Hosts is on, so nothing is added to the link line.
    src/peer/admission.hpp
    src/peer/crypto.cpp
    src/peer/crypto.hpp
    src/peer/hosts_view.hpp
    src/peer/keys.hpp
    src/peer/link.cpp
    src/peer/link.hpp
    src/peer/pairing.cpp
    src/peer/pairing.hpp
    src/peer/pairing_code.hpp
    src/peer/protocol.hpp
    src/peer/replay.hpp
    src/peer/store.cpp
    src/peer/store.hpp
    src/tray/hosts_bridge.hpp
    src/tray/hosts_controller.cpp
    src/tray/hosts_controller.hpp
    src/tray/hosts_dialog.cpp
    src/tray/hosts_dialog.hpp
    # The Hosts log: its own file and thread, kernel32 only.
    src/hostlog/frame.hpp
    src/hostlog/writer.cpp
    src/hostlog/writer.hpp
    src/resources/GpuThermalGuard.rc
    "${GTG_GENERATED_DIR}/GpuThermalGuard.manifest"
)
target_include_directories(GpuThermalGuard PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    # so rc.exe can find the generated gtg_version.h
    "${GTG_GENERATED_DIR}")
target_link_libraries(GpuThermalGuard PRIVATE
    gtg_core
    gtg_nvml
    gtg_telemetry
    gtg_snapshot
    gtg_build_options
    wtl
    shell32
    comctl32
    uxtheme
    gdiplus
    wtsapi32
    dwmapi
    advapi32
    tdh
)
if(GTG_OSD_CLICK_THROUGH)
    target_compile_definitions(GpuThermalGuard PRIVATE GTG_OSD_CLICK_THROUGH=1)
else()
    target_compile_definitions(GpuThermalGuard PRIVATE GTG_OSD_CLICK_THROUGH=0)
endif()
target_link_options(GpuThermalGuard PRIVATE /MANIFESTUAC:NO)

include(CTest)
# On by default: the in-game overlay is part
# of GTG. gtg_overlay.dll is built beside the EXE; the EXE shows its overlay
# controls only when that DLL is present, so one EXE serves both downloads.
# imgui comes from vcpkg (vcpkg.json, x64-windows-static). OFF builds need
# neither vcpkg nor splice.
option(GTG_FEATURE_OVERLAY "Build the in-game overlay (gtg_overlay.dll and its host in GpuThermalGuard.exe)" ON)
if(GTG_FEATURE_OVERLAY)
    add_subdirectory(overlay/integration)
endif()
if(BUILD_TESTING)
    add_executable(gtg_tests
        tests/test_main.cpp
        tests/drvevent_tests.cpp
        src/drvevent/alert_window.cpp
        src/drvevent/lookup.cpp
        src/drvevent/monitor.cpp
        src/drvevent/watcher.cpp
        src/supervision/supervisor.cpp
        tests/wtl_compile_probe.cpp
        src/logging/logger.cpp
        src/hostlog/writer.cpp
        src/peer/crypto.cpp
        src/peer/link.cpp
        src/peer/pairing.cpp
        # The sampler thread itself, for Details: read-only queries of this
        # machine's processes, and its network trace, which needs Administrator
        # and reports itself unavailable without it.
        src/topapp/network_meter.cpp
        src/topapp/sampler.cpp
        src/topapp/working_directory.cpp
    )
    # ws2_32 for the loopback test's own socket; the link itself resolves
    # Winsock at run time.
    target_link_libraries(gtg_tests PRIVATE gtg_core gtg_telemetry gtg_snapshot
        gtg_build_options nvml_headers wtl user32 gdi32 advapi32 ws2_32)
    # The driver-event tests wait for real windows and child processes, so they
    # run beside the rest. The two together are the whole list.
    set(GTG_DRIVER_EVENT_TESTS "Driver,WorkingLimit,AlertOutlives")
    add_test(NAME gtg_tests COMMAND gtg_tests --skip ${GTG_DRIVER_EVENT_TESTS})
    add_test(NAME gtg_driver_event_tests COMMAND gtg_tests --only ${GTG_DRIVER_EVENT_TESTS})
    set_tests_properties(gtg_driver_event_tests PROPERTIES TIMEOUT 60)
    # About 30 s here, 7 of them the end job's real processes, one of which
    # has to stay unresponsive for the 5 s Windows takes to call it hung.
    set_tests_properties(gtg_tests PROPERTIES TIMEOUT 90)

    # The protection worker's own thread against a card, a registry and a
    # supervisor made of variables: no NVML and no registry. About 35 s, most of
    # it the worker's own clock.
    add_executable(gtg_worker_tests
        tests/worker_tests.cpp
        src/protection/local_protection_worker.cpp
        src/logging/logger.cpp
    )
    target_link_libraries(gtg_worker_tests PRIVATE gtg_core gtg_build_options nvml_headers)
    add_test(NAME gtg_worker_tests COMMAND gtg_worker_tests)
    set_tests_properties(gtg_worker_tests PROPERTIES TIMEOUT 120)

    # The driver alert, played from recorded events through GTG's own listener:
    # no reset, no System log and no registry involved. A test tool: never part
    # of a release.
    add_executable(gtg_driver_alert_demo WIN32
        tests/driver_alert_demo.cpp
        src/drvevent/alert_window.cpp
        src/drvevent/lookup.cpp
        src/drvevent/monitor.cpp
        src/drvevent/watcher.cpp
        src/logging/logger.cpp
    )
    target_include_directories(gtg_driver_alert_demo PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(gtg_driver_alert_demo PRIVATE gtg_build_options user32 gdi32 advapi32
        shell32 ole32)

    # Paired hosts on one machine, on GTG's own peer module, for testing Hosts
    # without other PCs. A test tool: never part of a release.
    add_executable(gtg_fake_hosts
        tests/fake_hosts.cpp
        src/logging/logger.cpp
        src/peer/crypto.cpp
        src/peer/link.cpp
        src/peer/pairing.cpp
    )
    target_include_directories(gtg_fake_hosts PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(gtg_fake_hosts PRIVATE gtg_build_options ws2_32 user32 advapi32
        shell32 ole32)
    add_test(NAME gtg_fake_hosts_selftest COMMAND gtg_fake_hosts selftest)
    set_tests_properties(gtg_fake_hosts_selftest PROPERTIES TIMEOUT 60)

    if(GTG_BUILD_INTERACTIVE_SMOKE)
        add_executable(gtg_osd_fps_smoke
            tests/osd_overlay_smoke.cpp
            src/logging/logger.cpp
            # The overlay's network action reaches the real probe; the smoke
            # build includes the overlay whole, so it needs the same source.
            src/net/estats_win32.cpp
            src/fps/dxgi_observer.cpp
        )
        target_include_directories(gtg_osd_fps_smoke PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(gtg_osd_fps_smoke PRIVATE
            gtg_telemetry gtg_build_options wtl gdiplus wtsapi32 dwmapi advapi32
            user32 gdi32 shell32 tdh)
        add_test(NAME gtg_osd_fps_smoke COMMAND gtg_osd_fps_smoke)
        set_tests_properties(gtg_osd_fps_smoke PROPERTIES TIMEOUT 30)
        add_executable(gtg_fps_history_chart_smoke
            tests/fps_history_chart_smoke.cpp
            src/tray/history_chart.cpp
        )
        target_include_directories(gtg_fps_history_chart_smoke PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(gtg_fps_history_chart_smoke PRIVATE
            gtg_telemetry gtg_build_options wtl gdiplus user32 gdi32)
        add_test(NAME gtg_fps_history_chart_smoke
            COMMAND gtg_fps_history_chart_smoke)
        set_tests_properties(gtg_fps_history_chart_smoke PROPERTIES TIMEOUT 15)
        add_executable(gtg_dpi_legibility_bench
            tests/dpi_legibility_probe.cpp
            src/tray/history_chart.cpp
        )
        target_include_directories(gtg_dpi_legibility_bench PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(gtg_dpi_legibility_bench PRIVATE
            gtg_telemetry gtg_build_options wtl gdiplus user32 gdi32)
        add_test(NAME gtg_dpi_legibility_bench
            COMMAND gtg_dpi_legibility_bench
                    "${CMAKE_CURRENT_BINARY_DIR}/dpi-legibility" 96)
        set_tests_properties(gtg_dpi_legibility_bench PROPERTIES TIMEOUT 30)
        add_executable(gtg_fps_observer_smoke
            tests/fps_observer_smoke.cpp
            src/fps/dxgi_observer.cpp
        )
        target_include_directories(gtg_fps_observer_smoke PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(gtg_fps_observer_smoke PRIVATE
            GTG_FPS_ISOLATED_SMOKE=1)
        target_link_libraries(gtg_fps_observer_smoke PRIVATE
            gtg_build_options advapi32 tdh user32)
    endif()
endif()

# The updater's build; OPTIONAL, so a tree without src/update still configures.
include("${CMAKE_CURRENT_LIST_DIR}/src/update/update.cmake" OPTIONAL)

# cmdkeeper's live jobs: Details lists them under its table, and a paired
# host's view names the job behind its load. Off by default; nothing of it is
# built without the option. The pipe client is kernel32 only, so nothing is
# added to the link line.
option(GTG_FEATURE_CKP "Read cmdkeeper's live jobs for Details and the Host View" OFF)
if(GTG_FEATURE_CKP)
    target_sources(GpuThermalGuard PRIVATE
        src/ckp/status.hpp
        src/ckp/watcher.cpp
        src/ckp/watcher.hpp
        src/topapp/jobs.hpp)
    target_compile_definitions(GpuThermalGuard PRIVATE GTG_FEATURE_CKP)
    if(BUILD_TESTING)
        target_sources(gtg_tests PRIVATE tests/ckp_tests.cpp src/ckp/watcher.cpp)
        # Every target that compiles the link, the sampler or the overlay with
        # the feature's members compiles them with the same definition.
        foreach(target gtg_tests gtg_fake_hosts gtg_osd_fps_smoke)
            if(TARGET ${target})
                target_compile_definitions(${target} PRIVATE GTG_FEATURE_CKP)
            endif()
        endforeach()
    endif()
endif()

# Agents: a pipe on which a program without administrator rights may ask GTG
# for its status and, as far as the person ticked in GTG's window, change its
# settings; and gtg-mcp.exe, the program that does so for an MCP client. Off by
# default; nothing of it is built without the option. GTG's side is kernel32 and
# advapi32 only, so nothing is added to the link line.
option(GTG_FEATURE_MCP "Let permitted agents ask GTG over a local pipe, and build gtg-mcp.exe" OFF)
if(GTG_FEATURE_MCP)
    target_sources(GpuThermalGuard PRIVATE
        src/agent/guide.hpp
        src/agent/journal.hpp
        src/agent/json_out.hpp
        src/agent/policy.hpp
        src/agent/protocol.hpp
        src/agent/server.cpp
        src/agent/server.hpp
        src/tray/agent.rc
        src/tray/agent_access.cpp
        src/tray/agent_access.hpp
        src/tray/agent_answers.hpp
        src/tray/agent_dialog.cpp
        src/tray/agent_dialog.hpp
        src/tray/agent_guide.cpp
        src/tray/agent_guide.hpp
        src/tray/agent_resource.h
    )
    target_compile_definitions(GpuThermalGuard PRIVATE GTG_FEATURE_MCP)

    # The program an agent starts, with ordinary rights and nothing beside it.
    # nvml.dll and wevtapi.dll are loaded when needed.
    set(GTG_MCP_SOURCES
        src/drvevent/watcher.cpp
        src/logging/logger.cpp
        src/mcp/card.cpp
        src/mcp/card.hpp
        src/mcp/driver_log.cpp
        src/mcp/driver_log.hpp
        src/mcp/measure.hpp
        src/mcp/pipe_client.cpp
        src/mcp/pipe_client.hpp
        src/mcp/session.cpp
        src/mcp/session.hpp
        src/mcp/tools.cpp
        src/mcp/tools.hpp
        src/mcp/versions.hpp
        src/settings/settings.cpp
        src/update/json.cpp
        src/update/preconditions.cpp
    )
    add_executable(gtg_mcp src/mcp/main.cpp src/mcp/gtg_mcp.rc ${GTG_MCP_SOURCES})
    set_target_properties(gtg_mcp PROPERTIES OUTPUT_NAME gtg-mcp)
    target_include_directories(gtg_mcp PRIVATE "${GTG_GENERATED_DIR}")
    target_link_libraries(gtg_mcp PRIVATE gtg_core gtg_build_options nvml_headers advapi32)
    if(MSVC)
        target_link_options(gtg_mcp PRIVATE
            $<$<CONFIG:Release>:/INCREMENTAL:NO /OPT:REF /OPT:ICF>)
    endif()

    if(BUILD_TESTING)
        # GTG's side against the real worker and a card made of variables, over a
        # pipe of the test's own.
        add_executable(gtg_agent_tests
            tests/agent_tests.cpp
            src/agent/server.cpp
            src/logging/logger.cpp
            src/mcp/pipe_client.cpp
            src/protection/local_protection_worker.cpp
            src/tray/agent_access.cpp
            src/tray/agent_guide.cpp
            src/update/json.cpp
        )
        target_link_libraries(gtg_agent_tests PRIVATE gtg_core gtg_build_options nvml_headers
            advapi32)
        add_test(NAME gtg_agent_tests COMMAND gtg_agent_tests)
        set_tests_properties(gtg_agent_tests PROPERTIES TIMEOUT 120)

        # gtg-mcp.exe as an agent starts it, against the stand-in for GTG above:
        # the same sources, but its pipe can be named.
        add_executable(gtg_mcp_under_test src/mcp/main.cpp ${GTG_MCP_SOURCES})
        target_compile_definitions(gtg_mcp_under_test PRIVATE GTG_MCP_UNDER_TEST)
        target_include_directories(gtg_mcp_under_test PRIVATE "${GTG_GENERATED_DIR}")
        target_link_libraries(gtg_mcp_under_test PRIVATE gtg_core gtg_build_options nvml_headers
            advapi32)
        add_dependencies(gtg_agent_tests gtg_mcp_under_test)

        # The program's parts, with a card and an Event Log made of variables and
        # HKLM turned to a key of the test's own.
        add_executable(gtg_mcp_tests tests/mcp_tests.cpp src/agent/server.cpp ${GTG_MCP_SOURCES})
        target_link_libraries(gtg_mcp_tests PRIVATE gtg_core gtg_build_options nvml_headers
            advapi32)
        add_test(NAME gtg_mcp_tests COMMAND gtg_mcp_tests)
        set_tests_properties(gtg_mcp_tests PROPERTIES TIMEOUT 120)
    endif()
endif()

if(MSVC)
    target_link_options(GpuThermalGuardProbe PRIVATE
        $<$<CONFIG:Release>:/INCREMENTAL:NO /OPT:REF /OPT:ICF>
    )
    target_link_options(GpuThermalGuard PRIVATE
        $<$<CONFIG:Release>:/INCREMENTAL:NO /OPT:REF /OPT:ICF>
    )
endif()

# ─── darkmodelib: the main window's dark theme ─────────────────────────────
# Static, /MT, into GpuThermalGuard.exe. MPL-2.0;
# the sources are used as published. Only src/tray/ui_theme.cpp includes it.
set(GTG_DMLIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/darkmodelib")
if(NOT EXISTS "${GTG_DMLIB_DIR}/src/Darkmodelib.cpp")
    message(FATAL_ERROR
        "third_party/darkmodelib is empty. Run: git submodule update --init third_party/darkmodelib")
endif()
add_library(gtg_darkmodelib STATIC
    ${GTG_DMLIB_DIR}/src/Darkmodelib.cpp
    ${GTG_DMLIB_DIR}/src/DmlibColor.cpp
    ${GTG_DMLIB_DIR}/src/DmlibDpi.cpp
    ${GTG_DMLIB_DIR}/src/DmlibHook.cpp
    ${GTG_DMLIB_DIR}/src/DmlibIni.cpp
    ${GTG_DMLIB_DIR}/src/DmlibPaintHelper.cpp
    ${GTG_DMLIB_DIR}/src/DmlibSubclass.cpp
    ${GTG_DMLIB_DIR}/src/DmlibSubclassControl.cpp
    ${GTG_DMLIB_DIR}/src/DmlibSubclassWindow.cpp
    ${GTG_DMLIB_DIR}/src/DmlibWinApi.cpp
)
target_include_directories(gtg_darkmodelib PUBLIC ${GTG_DMLIB_DIR}/include)
# The library's own build settings (vs.proj/darkmodelib.Cpp.props).
target_compile_definitions(gtg_darkmodelib PRIVATE
    _WINDOWS STRICT_TYPED_ITEMIDS NOMINMAX WIN32_LEAN_AND_MEAN VC_EXTRALEAN
    UNICODE _UNICODE _DARKMODELIB_NO_INI_CONFIG _DARKMODELIB_CUSTOM_MEM=0x002)
target_compile_options(gtg_darkmodelib PRIVATE /W3 /utf-8 /permissive-)
target_link_libraries(gtg_darkmodelib PUBLIC comctl32 uxtheme dwmapi gdi32 user32 shlwapi)
target_link_libraries(GpuThermalGuard PRIVATE gtg_darkmodelib)

# ─── QR Code generator (Project Nayuki, MIT): the Hosts pairing code ────────
# Static, /MT, into GpuThermalGuard.exe. Vendored unmodified; standard library
# only. Its own warning level, as darkmodelib's: it is not GTG's code.
add_library(gtg_qrcodegen STATIC third_party/qrcodegen/qrcodegen.cpp)
target_include_directories(gtg_qrcodegen SYSTEM PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/qrcodegen")
target_compile_options(gtg_qrcodegen PRIVATE /W3 /utf-8 /permissive- /EHsc)
target_link_libraries(GpuThermalGuard PRIVATE gtg_qrcodegen)

# ─── Research: the UI theme lab ────────────────────────────────────────────
# Off by default. The lab shows the production IDD_MAIN dialog and
# HistoryChart with fabricated readings, themed by darkmodelib; it never
# touches NVML, the service or settings. Kept as the tool for tuning colours.
# See docs/ui-modernization-research-20261003.md.
option(GTG_BUILD_UI_THEME_LAB "Build the darkmodelib UI theme lab (research)" OFF)
if(GTG_BUILD_UI_THEME_LAB)
    add_executable(gtg_ui_theme_lab WIN32
        tests/ui_theme_lab.cpp
        src/tray/history_chart.cpp
        src/resources/GpuThermalGuard.rc
        tests/ui_theme_lab.manifest
    )
    target_include_directories(gtg_ui_theme_lab PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src" "${GTG_GENERATED_DIR}")
    target_link_libraries(gtg_ui_theme_lab PRIVATE
        gtg_darkmodelib gtg_telemetry gtg_build_options wtl gdiplus comctl32 uxtheme)
endif()
