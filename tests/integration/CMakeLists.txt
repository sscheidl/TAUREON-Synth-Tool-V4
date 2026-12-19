add_executable(stage2_winmm_local Stage2WinmmLocal.cpp)
target_link_libraries(stage2_winmm_local PRIVATE taureon_winmm_transport)
target_compile_definitions(stage2_winmm_local PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(stage2_winmm_local PRIVATE /W4 /permissive- /EHsc)

find_program(TAUREON_PWSH_EXECUTABLE NAMES pwsh powershell REQUIRED)
add_test(NAME stage2_local_winmm_wms_loopback
    COMMAND "${TAUREON_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${PROJECT_SOURCE_DIR}/tools/RunStage2WinmmWmsLoopback.ps1"
            -Executable "$<TARGET_FILE:stage2_winmm_local>" -Cycles 100)
set_tests_properties(stage2_local_winmm_wms_loopback PROPERTIES
    LABELS "stage2;local-midi;integration;winmm"
    RESOURCE_LOCK "local-midi-environment"
    SKIP_RETURN_CODE 77
    TIMEOUT 120)

add_executable(stage3_winmm_local Stage3WinmmLocal.cpp)
target_link_libraries(stage3_winmm_local PRIVATE taureon_winmm_transport)
target_compile_definitions(stage3_winmm_local PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(stage3_winmm_local PRIVATE /W4 /permissive- /EHsc)
add_test(NAME stage3_local_winmm_realtime
    COMMAND "${TAUREON_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${PROJECT_SOURCE_DIR}/tools/RunStage3WmsLoopback.ps1"
            -Executable "$<TARGET_FILE:stage3_winmm_local>" -Cycles 100)
set_tests_properties(stage3_local_winmm_realtime PROPERTIES
    LABELS "stage3;local-midi;integration;winmm;realtime;byte-integrity"
    RESOURCE_LOCK "local-midi-environment"
    SKIP_RETURN_CODE 77
    TIMEOUT 180)

if(TARGET taureon_wms_transport)
    add_executable(stage2_wms_local Stage2WmsLocal.cpp)
    target_link_libraries(stage2_wms_local PRIVATE taureon_wms_transport)
    include("${PROJECT_SOURCE_DIR}/cmake/TaureonWmsSdk.cmake")
    taureon_deploy_wms_runtime(stage2_wms_local)
    target_compile_definitions(stage2_wms_local PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(stage2_wms_local PRIVATE /W4 /permissive- /EHsc)
    add_test(NAME stage2_local_wms_lifecycle
        COMMAND "${TAUREON_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
                -File "${PROJECT_SOURCE_DIR}/tools/RunStage2WinmmWmsLoopback.ps1"
                -Executable "$<TARGET_FILE:stage2_wms_local>" -Cycles 100)
    set_tests_properties(stage2_local_wms_lifecycle PROPERTIES
        LABELS "stage2;local-midi;integration;wms"
        RESOURCE_LOCK "local-midi-environment"
        SKIP_RETURN_CODE 77
        TIMEOUT 180)

    add_test(NAME stage2_local_wms_transport_churn
        COMMAND stage2_wms_local --churn 25)
    set_tests_properties(stage2_local_wms_transport_churn PROPERTIES
        LABELS "stage2;local-midi;integration;wms"
        RESOURCE_LOCK "local-midi-environment"
        SKIP_RETURN_CODE 77
        TIMEOUT 180)

    add_executable(stage3_wms_local Stage3WmsLocal.cpp)
    target_link_libraries(stage3_wms_local PRIVATE taureon_wms_transport)
    taureon_deploy_wms_runtime(stage3_wms_local)
    target_compile_definitions(stage3_wms_local PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(stage3_wms_local PRIVATE /W4 /permissive- /EHsc)
    add_test(NAME stage3_local_wms_realtime
        COMMAND "${TAUREON_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
                -File "${PROJECT_SOURCE_DIR}/tools/RunStage3WmsLoopback.ps1"
                -Executable "$<TARGET_FILE:stage3_wms_local>" -Cycles 100)
    set_tests_properties(stage3_local_wms_realtime PROPERTIES
        LABELS "stage3;local-midi;integration;wms;realtime;byte-integrity"
        RESOURCE_LOCK "local-midi-environment"
        SKIP_RETURN_CODE 77
        TIMEOUT 180)
    add_test(NAME stage3_local_wms_large_sysex
        COMMAND "${TAUREON_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
                -File "${PROJECT_SOURCE_DIR}/tools/RunStage3WmsLoopback.ps1"
                -Executable "$<TARGET_FILE:stage3_wms_local>" -Cycles 1 -LargeSysExBytes 65536)
    set_tests_properties(stage3_local_wms_large_sysex PROPERTIES
        LABELS "stage3;local-midi;integration;wms;byte-integrity;large-data"
        RESOURCE_LOCK "local-midi-environment"
        SKIP_RETURN_CODE 77
        TIMEOUT 300)
endif()

if(TAUREON_BUILD_STAGE1_SPIKES)
    add_test(NAME stage2_local_stage1_winmm_byte_integrity
        COMMAND "${TAUREON_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
                -File "${PROJECT_SOURCE_DIR}/tools/RunStage1WinmmWmsLoopback.ps1" -Cycles 100)
    set_tests_properties(stage2_local_stage1_winmm_byte_integrity PROPERTIES
        LABELS "stage2;local-midi;integration;stage1-evidence;byte-integrity"
        RESOURCE_LOCK "local-midi-environment"
        TIMEOUT 180)
endif()

if(TARGET taureon_wms_transport)
    add_executable(stage5_product_host_local
        Stage5ProductHostLocal.cpp
        "${PROJECT_SOURCE_DIR}/src/app/ConnectionWorker.cpp"
        "${PROJECT_SOURCE_DIR}/src/app/NativeTransportFactory.cpp"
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
    set_target_properties(stage5_product_host_local PROPERTIES AUTOMOC ON)
    target_include_directories(stage5_product_host_local PRIVATE
        "${PROJECT_SOURCE_DIR}/tests")
    target_link_libraries(stage5_product_host_local PRIVATE
        taureon_midi_core taureon_winmm_transport taureon_wms_transport Qt6::Widgets)
    taureon_deploy_wms_runtime(stage5_product_host_local)
    target_compile_definitions(stage5_product_host_local PRIVATE
        TAUREON_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
        TAUREON_HAS_WMS_TRANSPORT=1)
    target_compile_options(stage5_product_host_local PRIVATE /W4 /permissive- /EHsc)
    add_test(NAME stage5_local_product_host_lifecycle
        COMMAND "${TAUREON_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
                -File "${PROJECT_SOURCE_DIR}/tools/RunStage5ProductHostLoopback.ps1"
                -Executable "$<TARGET_FILE:stage5_product_host_local>" -Cycles 5)
    set_tests_properties(stage5_local_product_host_lifecycle PROPERTIES
        LABELS "stage5;local-midi;integration;gui;winmm;wms"
        RESOURCE_LOCK "local-midi-environment"
        SKIP_RETURN_CODE 77
        TIMEOUT 120
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
endif()
