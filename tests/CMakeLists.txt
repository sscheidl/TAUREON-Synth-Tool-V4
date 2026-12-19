add_test(NAME wms_dependency_pin_configure
    COMMAND "${CMAKE_COMMAND}"
        "-DTAUREON_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DTAUREON_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/wms-pin-regression"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/WmsDependencyPinTests.cmake")
set_tests_properties(wms_dependency_pin_configure PROPERTIES LABELS "unit;ci;wms")
if(WIN32)
    find_program(taureon_powershell NAMES pwsh powershell REQUIRED)
    add_test(NAME wms_portable_deployment
        COMMAND "${taureon_powershell}" -NoProfile -File
            "${CMAKE_CURRENT_SOURCE_DIR}/powershell/WmsDeploymentTests.ps1"
            -TestRoot "${CMAKE_CURRENT_BINARY_DIR}/wms-deployment-regression")
    set_tests_properties(wms_portable_deployment PROPERTIES LABELS "unit;ci;wms")
endif()

add_test(NAME engine_header_version_check
    COMMAND "${CMAKE_COMMAND}"
        "-DTAUREON_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DTAUREON_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/engine-header-version-check"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EngineHeaderVersionCheckTests.cmake")
set_tests_properties(engine_header_version_check PROPERTIES LABELS "unit;ci")

add_executable(stage2_core_tests unit/Stage2CoreTests.cpp)
target_include_directories(stage2_core_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage2_core_tests PRIVATE taureon_midi_engine_testing)
if(MSVC)
    target_compile_options(stage2_core_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage2_core_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage2_core_unit COMMAND stage2_core_tests)
set_tests_properties(stage2_core_unit PROPERTIES LABELS "stage2;unit;ci")

function(taureon_add_stage3_unit target source)
    add_executable(${target} ${source})
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(${target} PRIVATE taureon_midi_engine_testing)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /EHsc)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES LABELS "stage3;unit;ci")
endfunction()

taureon_add_stage3_unit(stage3_midi_sysex_unit unit/Stage3MidiSysexTests.cpp)
taureon_add_stage3_unit(stage3_capture_core_unit unit/Stage3CaptureCoreTests.cpp)
taureon_add_stage3_unit(stage3_syx_file_unit unit/Stage3SyxFileTests.cpp)
taureon_add_stage3_unit(stage3_transfer_unit unit/Stage3TransferTests.cpp)
taureon_add_stage3_unit(stage3_transfer_control_unit unit/Stage3TransferControlTests.cpp)
taureon_add_stage3_unit(stage3_large_sysex_unit unit/Stage3LargeSysexTests.cpp)
taureon_add_stage3_unit(stage3_handle_growth_unit unit/Stage3HandleGrowthTests.cpp)
taureon_add_stage3_unit(stage3_ump_chunking_unit unit/Stage3UmpChunkingTests.cpp)
taureon_add_stage3_unit(stage3_wms_receive_queue_unit unit/Stage3WmsReceiveQueueTests.cpp)
taureon_add_stage3_unit(stage3_wms_endpoint_tracker_unit unit/Stage3WmsEndpointTrackerTests.cpp)
taureon_add_stage3_unit(stage3_wms_routes_unit unit/Stage3WmsRoutesTests.cpp)
taureon_add_stage3_unit(stage3_wms_watcher_stop_unit unit/Stage3WmsWatcherStopTests.cpp)
set_tests_properties(stage3_large_sysex_unit PROPERTIES LABELS "stage3;unit;ci;large-data")

if(TARGET taureon_winmm_transport)
    add_executable(stage2_winmm_header_tests unit/Stage2WinmmHeaderTests.cpp)
    target_include_directories(stage2_winmm_header_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(stage2_winmm_header_tests PRIVATE taureon_winmm_transport)
    target_compile_definitions(stage2_winmm_header_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(stage2_winmm_header_tests PRIVATE /W4 /permissive- /EHsc)
    add_test(NAME stage2_winmm_header_unit COMMAND stage2_winmm_header_tests)
    set_tests_properties(stage2_winmm_header_unit PROPERTIES LABELS "stage2;unit;ci;winmm")

    add_executable(stage2_winmm_transport_tests unit/Stage2WinmmTransportTests.cpp)
    target_include_directories(stage2_winmm_transport_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(stage2_winmm_transport_tests PRIVATE taureon_winmm_transport)
    target_compile_definitions(stage2_winmm_transport_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(stage2_winmm_transport_tests PRIVATE /W4 /permissive- /EHsc)
    add_test(NAME stage2_winmm_transport_unit COMMAND stage2_winmm_transport_tests)
    set_tests_properties(stage2_winmm_transport_unit PROPERTIES LABELS "stage2;unit;ci;winmm")

    add_executable(stage3_winmm_transport_tests unit/Stage3WinmmTransportTests.cpp)
    target_include_directories(stage3_winmm_transport_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(stage3_winmm_transport_tests PRIVATE taureon_winmm_transport)
    target_compile_definitions(stage3_winmm_transport_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(stage3_winmm_transport_tests PRIVATE /W4 /permissive- /EHsc)
    add_test(NAME stage3_winmm_transport_unit COMMAND stage3_winmm_transport_tests)
    set_tests_properties(stage3_winmm_transport_unit PROPERTIES LABELS "stage3;unit;ci;winmm")
endif()

if(NOT TAUREON_BUILD_PRODUCT_APP)
    return()
endif()

set(taureon_fixture_path "${CMAKE_CURRENT_BINARY_DIR}/fixtures/synthetic_summit_header.syx")
add_executable(taureon_generate_synthetic_summit unit/GenerateSyntheticSummit.cpp)
add_custom_command(OUTPUT "${taureon_fixture_path}"
    COMMAND $<TARGET_FILE:taureon_generate_synthetic_summit> "${taureon_fixture_path}"
    DEPENDS taureon_generate_synthetic_summit
    VERBATIM)
add_custom_target(taureon_test_fixture DEPENDS "${taureon_fixture_path}")

function(taureon_use_test_fixture target)
    add_dependencies(${target} taureon_test_fixture)
    target_compile_definitions(${target} PRIVATE
        TAUREON_TEST_FIXTURE_PATH="${taureon_fixture_path}")
endfunction()

add_executable(stage4_profile_tests unit/Stage4ProfileTests.cpp)
target_include_directories(stage4_profile_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage4_profile_tests PRIVATE taureon_midi_core)
target_compile_definitions(stage4_profile_tests PRIVATE TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(stage4_profile_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage4_profile_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage4_profile_unit COMMAND stage4_profile_tests)
set_tests_properties(stage4_profile_unit PROPERTIES LABELS "stage4;unit;ci")

find_package(Qt6 6.10 REQUIRED COMPONENTS Core Widgets)
add_test(NAME stage5_gui_smoke COMMAND taureon_app --smoke-test)
set_tests_properties(stage5_gui_smoke PROPERTIES
    LABELS "stage5;gui;ci"
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")

add_executable(stage5_application_tests
    unit/Stage5ApplicationTests.cpp
    "${PROJECT_SOURCE_DIR}/src/app/ConnectionWorker.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MidiMonitorFilterModel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MonitorEventBridge.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MidiMonitorModel.cpp")
target_include_directories(stage5_application_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_application_tests PRIVATE taureon_midi_core taureon_midi_engine_testing Qt6::Widgets)
if(MSVC)
    target_compile_options(stage5_application_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_application_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_application_unit COMMAND stage5_application_tests)
set_tests_properties(stage5_application_unit PROPERTIES
    LABELS "stage5;gui;unit;ci"
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")

add_executable(stage5_profile_followup_tests unit/Stage5ProfileFollowupTests.cpp)
target_include_directories(stage5_profile_followup_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_profile_followup_tests PRIVATE taureon_midi_core)
target_compile_definitions(stage5_profile_followup_tests PRIVATE TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(stage5_profile_followup_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_profile_followup_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_profile_followup_unit COMMAND stage5_profile_followup_tests)
set_tests_properties(stage5_profile_followup_unit PROPERTIES LABELS "stage5;unit;ci")

add_executable(stage5_profile_ui_tests
    unit/Stage5ProfileUiTests.cpp
    "${PROJECT_SOURCE_DIR}/src/gui/ProfileMatchPanel.cpp")
target_include_directories(stage5_profile_ui_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_profile_ui_tests PRIVATE taureon_midi_core Qt6::Widgets)
target_compile_definitions(stage5_profile_ui_tests PRIVATE TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(stage5_profile_ui_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_profile_ui_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_profile_ui_unit COMMAND stage5_profile_ui_tests)
set_tests_properties(stage5_profile_ui_unit PROPERTIES
    LABELS "stage5;gui;unit;ci"
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")

add_executable(stage5_monitor_stress_tests
    unit/Stage5MonitorStressTests.cpp
    "${PROJECT_SOURCE_DIR}/src/gui/MonitorEventBridge.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MidiMonitorModel.cpp")
target_include_directories(stage5_monitor_stress_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_monitor_stress_tests PRIVATE taureon_midi_core Qt6::Core)
if(MSVC)
    target_compile_options(stage5_monitor_stress_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_monitor_stress_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_monitor_stress COMMAND stage5_monitor_stress_tests)
set_tests_properties(stage5_monitor_stress PROPERTIES
    LABELS "stage5;stress;ci"
    TIMEOUT 30
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")

add_executable(stage5_connection_worker_tests
    unit/Stage5ConnectionWorkerTests.cpp
    "${PROJECT_SOURCE_DIR}/src/app/ConnectionWorker.cpp")
target_include_directories(stage5_connection_worker_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_connection_worker_tests PRIVATE taureon_midi_core taureon_midi_engine_testing)
target_compile_definitions(stage5_connection_worker_tests PRIVATE
    TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(stage5_connection_worker_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_connection_worker_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_connection_worker_unit COMMAND stage5_connection_worker_tests)
set_tests_properties(stage5_connection_worker_unit PROPERTIES LABELS "stage5;unit;ci")

add_executable(stage5_connection_ui_tests
    unit/Stage5ConnectionUiTests.cpp
    "${PROJECT_SOURCE_DIR}/src/app/ConnectionWorker.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/DiagnosticsPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MainWindow.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/LibrarianPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MidiMonitorFilterModel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MonitorEventBridge.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MidiMonitorModel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/ProfileMatchPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/SettingsPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/SysExTransferPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/SysExManagerPanel.cpp")
set_target_properties(stage5_connection_ui_tests PROPERTIES AUTOMOC ON)
target_include_directories(stage5_connection_ui_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_connection_ui_tests PRIVATE taureon_midi_core taureon_midi_engine_testing Qt6::Widgets)
target_compile_definitions(stage5_connection_ui_tests PRIVATE
    TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(stage5_connection_ui_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_connection_ui_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_connection_ui_unit COMMAND stage5_connection_ui_tests)
set_tests_properties(stage5_connection_ui_unit PROPERTIES
    LABELS "stage5;gui;unit;ci"
    TIMEOUT 20
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")

# Developer-only visual preview generator: it captures the actual MainWindow workspaces for
# CI artifact inspection. It is deliberately not a CTest or visual/High-DPI gate.
add_executable(stage5_gui_preview_capture
    unit/Stage5GuiPreviewCapture.cpp
    "${PROJECT_SOURCE_DIR}/src/app/ConnectionWorker.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/DiagnosticsPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MainWindow.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/LibrarianPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MidiMonitorFilterModel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MonitorEventBridge.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/MidiMonitorModel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/ProfileMatchPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/SettingsPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/SysExTransferPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/SysExManagerPanel.cpp")
set_target_properties(stage5_gui_preview_capture PROPERTIES AUTOMOC ON)
target_include_directories(stage5_gui_preview_capture PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_gui_preview_capture PRIVATE taureon_midi_core taureon_midi_engine_testing Qt6::Widgets)
target_compile_definitions(stage5_gui_preview_capture PRIVATE
    TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(stage5_gui_preview_capture PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_gui_preview_capture PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(stage5_sysex_transfer_session_tests unit/Stage5SysExTransferSessionTests.cpp)
target_include_directories(stage5_sysex_transfer_session_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_sysex_transfer_session_tests PRIVATE taureon_midi_core taureon_midi_engine_testing)
target_compile_definitions(stage5_sysex_transfer_session_tests PRIVATE
    TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
    TAUREON_TEST_OUTPUT_DIR="$<TARGET_FILE_DIR:stage5_sysex_transfer_session_tests>")
if(MSVC)
    target_compile_options(stage5_sysex_transfer_session_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_sysex_transfer_session_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_sysex_transfer_session_unit COMMAND stage5_sysex_transfer_session_tests)
set_tests_properties(stage5_sysex_transfer_session_unit PROPERTIES LABELS "stage5;unit;ci")


add_executable(stage5_sysex_manager_tests unit/Stage5SysExManagerTests.cpp)
target_include_directories(stage5_sysex_manager_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_sysex_manager_tests PRIVATE taureon_midi_core)
target_compile_definitions(stage5_sysex_manager_tests PRIVATE
    TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
    TAUREON_TEST_OUTPUT_DIR="$<TARGET_FILE_DIR:stage5_sysex_manager_tests>")
if(MSVC)
    target_compile_options(stage5_sysex_manager_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_sysex_manager_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_sysex_manager_unit COMMAND stage5_sysex_manager_tests)
set_tests_properties(stage5_sysex_manager_unit PROPERTIES LABELS "stage5;unit;ci")

add_executable(stage5_sysex_manager_ui_tests
    unit/Stage5SysExManagerUiTests.cpp
    "${PROJECT_SOURCE_DIR}/src/gui/SysExManagerPanel.cpp")
set_target_properties(stage5_sysex_manager_ui_tests PROPERTIES AUTOMOC ON)
target_include_directories(stage5_sysex_manager_ui_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_sysex_manager_ui_tests PRIVATE taureon_midi_core Qt6::Widgets)
target_compile_definitions(stage5_sysex_manager_ui_tests PRIVATE TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(stage5_sysex_manager_ui_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_sysex_manager_ui_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_sysex_manager_ui_unit COMMAND stage5_sysex_manager_ui_tests)
set_tests_properties(stage5_sysex_manager_ui_unit PROPERTIES
    LABELS "stage5;gui;unit;ci"
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")


add_executable(stage5_settings_diagnostics_tests unit/Stage5SettingsDiagnosticsTests.cpp)
target_include_directories(stage5_settings_diagnostics_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_settings_diagnostics_tests PRIVATE taureon_midi_core)
target_compile_definitions(stage5_settings_diagnostics_tests PRIVATE
    TAUREON_TEST_OUTPUT_DIR="$<TARGET_FILE_DIR:stage5_settings_diagnostics_tests>")
if(MSVC)
    target_compile_options(stage5_settings_diagnostics_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_settings_diagnostics_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_settings_diagnostics_unit COMMAND stage5_settings_diagnostics_tests)
set_tests_properties(stage5_settings_diagnostics_unit PROPERTIES LABELS "stage5;unit;ci")

add_executable(stage5_settings_diagnostics_ui_tests
    unit/Stage5SettingsDiagnosticsUiTests.cpp
    "${PROJECT_SOURCE_DIR}/src/app/ConnectionWorker.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/DiagnosticsPanel.cpp"
    "${PROJECT_SOURCE_DIR}/src/gui/SettingsPanel.cpp")
target_include_directories(stage5_settings_diagnostics_ui_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_settings_diagnostics_ui_tests PRIVATE taureon_midi_core taureon_midi_engine_testing Qt6::Widgets)
target_compile_definitions(stage5_settings_diagnostics_ui_tests PRIVATE
    TAUREON_TEST_OUTPUT_DIR="$<TARGET_FILE_DIR:stage5_settings_diagnostics_ui_tests>")
if(MSVC)
    target_compile_options(stage5_settings_diagnostics_ui_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_settings_diagnostics_ui_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_settings_diagnostics_ui_unit COMMAND stage5_settings_diagnostics_ui_tests)
set_tests_properties(stage5_settings_diagnostics_ui_unit PROPERTIES
    LABELS "stage5;gui;unit;ci"
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")


add_executable(stage5_librarian_tests
    unit/Stage5LibrarianTests.cpp
    "${PROJECT_SOURCE_DIR}/src/gui/LibrarianPanel.cpp")
set_target_properties(stage5_librarian_tests PROPERTIES AUTOMOC ON)
target_include_directories(stage5_librarian_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(stage5_librarian_tests PRIVATE taureon_midi_core Qt6::Widgets)
target_compile_definitions(stage5_librarian_tests PRIVATE TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(stage5_librarian_tests PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(stage5_librarian_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME stage5_librarian_unit COMMAND stage5_librarian_tests)
set_tests_properties(stage5_librarian_unit PROPERTIES
    LABELS "stage5;gui;unit;ci"
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")

foreach(target IN ITEMS
    stage4_profile_tests
    stage5_profile_followup_tests
    stage5_profile_ui_tests
    stage5_connection_worker_tests
    stage5_connection_ui_tests
    stage5_sysex_transfer_session_tests
    stage5_sysex_manager_tests
    stage5_sysex_manager_ui_tests
    stage5_librarian_tests)
    taureon_use_test_fixture(${target})
endforeach()

option(TAUREON_ENABLE_LOCAL_MIDI_INTEGRATION_TESTS
    "Register local-only WMS/WinMM integration regressions" OFF)
if(TAUREON_ENABLE_LOCAL_MIDI_INTEGRATION_TESTS AND WIN32)
    add_subdirectory(integration)
endif()
