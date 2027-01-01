cmake_minimum_required(VERSION 3.20)
project(honormanager VERSION 0.2.1 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "honormanager requires Windows")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "honormanager requires a 64-bit (x64) target")
endif()

enable_language(RC)

find_package(CLI11 2.4 CONFIG QUIET)
if(NOT TARGET CLI11::CLI11)
    include(FetchContent)
    FetchContent_Declare(CLI11
        GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
        GIT_TAG v2.4.2
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(CLI11)
endif()

add_executable(honormanager
    src/main.cpp
    src/icons/honormanager-cli.rc
    src/cli/audio_commands.cpp
    src/cli/battery_command.cpp
    src/cli/diagnose_commands.cpp
    src/cli/display_commands.cpp
    src/cli/firmware_commands.cpp
    src/cli/touch_commands.cpp
    src/features/battery.cpp
    src/features/charger_monitor.cpp
    src/features/firmware_settings.cpp
    src/features/sensors.cpp
    src/gui/snapshot.cpp
    src/hardware/color_lut.cpp
    src/hardware/honor_wmi.cpp
    src/hardware/machine_model.cpp
    src/ipc/local_server.cpp
    src/log.cpp
)
target_include_directories(honormanager PRIVATE src)
target_compile_features(honormanager PRIVATE cxx_std_20)
target_compile_definitions(honormanager PRIVATE
    NOMINMAX WIN32_LEAN_AND_MEAN HONORMANAGER_VERSION="${PROJECT_VERSION}"
)
target_link_libraries(honormanager PRIVATE CLI11::CLI11 wbemuuid ole32 oleaut32 advapi32
    uuid user32 gdi32 mscms dxva2 hid setupapi cfgmgr32 shell32)
if(MSVC)
    target_compile_options(honormanager PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive->)
    set_property(TARGET honormanager PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
    target_compile_options(honormanager PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic>)
    target_link_options(honormanager PRIVATE -static $<$<CONFIG:Release>:-s>)
endif()

add_executable(honormanager-gui WIN32
    src/gui/startup_task.cpp
    src/gui/window.cpp
    src/gui/honormanager-gui.rc
    src/ipc/local_server.cpp
    src/log.cpp
)
set_property(SOURCE src/icons/honormanager-cli.rc APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/icons/honormanager-cli.ico")
set_property(SOURCE src/gui/honormanager-gui.rc APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/icons/honormanager-gui.ico")
target_include_directories(honormanager-gui PRIVATE src src/gui)
target_compile_features(honormanager-gui PRIVATE cxx_std_20)
target_compile_definitions(honormanager-gui PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(honormanager-gui PRIVATE advapi32 comctl32 user32 gdi32 shell32 ole32 oleaut32 taskschd uuid)
add_dependencies(honormanager-gui honormanager)
if(MSVC)
    target_compile_options(honormanager-gui PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/utf-8>)
    target_link_options(honormanager-gui PRIVATE /MANIFEST:NO)
    set_property(TARGET honormanager-gui PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
    target_compile_options(honormanager-gui PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic>)
    target_link_options(honormanager-gui PRIVATE -static $<$<CONFIG:Release>:-s>)
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(battery_tests tests/battery_tests.cpp src/features/battery.cpp)
    target_include_directories(battery_tests PRIVATE src)
    target_compile_features(battery_tests PRIVATE cxx_std_20)
    add_test(NAME battery_protocol COMMAND battery_tests)
    add_executable(policy_tests tests/policy_tests.cpp)
    target_include_directories(policy_tests PRIVATE src)
    target_compile_features(policy_tests PRIVATE cxx_std_20)
    add_test(NAME policy_rules COMMAND policy_tests)
    add_executable(startup_tests tests/startup_tests.cpp src/gui/startup_task.cpp src/ipc/local_server.cpp src/log.cpp)
    target_include_directories(startup_tests PRIVATE src src/gui)
    target_compile_features(startup_tests PRIVATE cxx_std_20)
    target_compile_definitions(startup_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(startup_tests PRIVATE advapi32 shell32 ole32 oleaut32 taskschd uuid)
    add_test(NAME startup_task_xml COMMAND startup_tests)
    add_test(NAME cli_help COMMAND honormanager battery --help)
    add_test(NAME cli_invalid_thresholds COMMAND honormanager --direct battery set --start 80 --stop 70)
    set_tests_properties(cli_invalid_thresholds PROPERTIES
        PASS_REGULAR_EXPRESSION "Expected 0 <= start < stop <= 100")
    add_test(NAME cli_rejects_icc_path COMMAND honormanager --direct display icc set "../unsafe.icc")
    set_tests_properties(cli_rejects_icc_path PROPERTIES
        PASS_REGULAR_EXPRESSION "filename without a path")
    add_test(NAME cli_requires_server_for_awake COMMAND honormanager --direct display awake on)
    set_tests_properties(cli_requires_server_for_awake PROPERTIES
        PASS_REGULAR_EXPRESSION "requires a running server")
    add_test(NAME hunter_experiment_requires_adapter_confirmation
        COMMAND honormanager --direct performance experiment hunter)
    set_tests_properties(hunter_experiment_requires_adapter_confirmation PROPERTIES
        PASS_REGULAR_EXPRESSION "Confirm the supported HONOR power adapter")
    add_test(NAME hunter_fan_requires_adapter_confirmation
        COMMAND honormanager --direct performance fan set 3)
    set_tests_properties(hunter_fan_requires_adapter_confirmation PROPERTIES
        PASS_REGULAR_EXPRESSION "Confirm the supported HONOR power adapter")
    add_test(NAME hunter_fan_high_presets_require_original_adapter
        COMMAND honormanager --direct performance fan set 5 --confirm-oem-adapter)
    set_tests_properties(hunter_fan_high_presets_require_original_adapter PROPERTIES
        PASS_REGULAR_EXPRESSION "Confirm the original 200 W HONOR adapter")
    add_test(NAME cli_diagnose COMMAND honormanager --direct diagnose)
    set_tests_properties(cli_diagnose PROPERTIES
        PASS_REGULAR_EXPRESSION "firmware_supported=")
    find_program(PWSH_EXECUTABLE pwsh)
    if(PWSH_EXECUTABLE)
        add_test(NAME ipc_smoke
            COMMAND ${PWSH_EXECUTABLE} -NoProfile -File
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/ipc_smoke.ps1 $<TARGET_FILE:honormanager>)
        set_tests_properties(ipc_smoke PROPERTIES TIMEOUT 60)
    endif()
endif()

install(TARGETS honormanager honormanager-gui RUNTIME DESTINATION .)
install(FILES LICENSE DESTINATION .)
install(DIRECTORY licenses/ DESTINATION licenses FILES_MATCHING PATTERN "*.txt")

set(CPACK_GENERATOR "ZIP;NSIS")
set(CPACK_PACKAGE_NAME "HonorManager")
set(CPACK_PACKAGE_VENDOR "HonorManager")
set(CPACK_PACKAGE_FILE_NAME "HonorManager-${PROJECT_VERSION}-win64")
set(CPACK_PACKAGE_INSTALL_DIRECTORY "Honor Manager")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
set(CPACK_PACKAGE_EXECUTABLES "honormanager-gui;Honor Manager")
set(CPACK_NSIS_EXECUTABLES_DIRECTORY ".")
set(CPACK_NSIS_INSTALLED_ICON_NAME "honormanager-gui.exe")
set(CPACK_NSIS_MUI_ICON "${CMAKE_CURRENT_SOURCE_DIR}/src/icons/honormanager-gui.ico")
set(CPACK_NSIS_MUI_UNIICON "${CPACK_NSIS_MUI_ICON}")
include(CPack)
