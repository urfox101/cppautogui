cmake_minimum_required(VERSION 3.24)
project(cppautogui_visual VERSION 0.5.3 LANGUAGES CXX)

if(NOT WIN32 OR NOT MINGW OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR
   NOT CMAKE_CXX_COMPILER_VERSION MATCHES "^12\\." OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Use x86-64 MinGW-w64 GCC 12 POSIX/MSVCRT to link the supplied 0.3.2 archive.")
endif()

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(sdk_root "${CMAKE_CURRENT_SOURCE_DIR}/..")
add_library(autogui_sdk STATIC IMPORTED)
set_target_properties(autogui_sdk PROPERTIES
    IMPORTED_LOCATION "${sdk_root}/windows-x86_64/libautogui.a"
    INTERFACE_INCLUDE_DIRECTORIES "${sdk_root}/include")

# The digest also allows using an offline copy in the build tree.
set(json_dir "${CMAKE_CURRENT_BINARY_DIR}/deps/nlohmann")
file(MAKE_DIRECTORY "${json_dir}")
file(DOWNLOAD "https://github.com/nlohmann/json/releases/download/v3.12.0/json.hpp"
    "${json_dir}/json.hpp" TLS_VERIFY ON
    EXPECTED_HASH SHA256=aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS tools.json)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/tools.json" TOOL_DEFINITIONS)
configure_file(catalog_data.hpp.in catalog_data.hpp @ONLY)
# trycua/cua-inspired extension tools, one definition file per module.
foreach(module input clipboard observe recording)
    string(TOUPPER "${module}" module_upper)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS parity/cua/${module}.json)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/parity/cua/${module}.json" CUA_${module_upper}_TOOLS)
endforeach()
configure_file(parity/cua_tools_data.hpp.in cua_tools_data.hpp @ONLY)

add_library(visual_capture STATIC capture.cpp wic_png.cpp)
target_link_libraries(visual_capture PUBLIC autogui_sdk windowscodecs ole32 crypt32 uuid gdi32 user32)
target_compile_features(visual_capture PUBLIC cxx_std_20)
target_compile_options(visual_capture PRIVATE -Wall -Wextra -Wpedantic)

# rsautogui 3e52013 tool contract (all 27 tools), ported under parity/.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS parity/rsautogui_tools.json)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/parity/rsautogui_tools.json" PARITY_TOOL_DEFINITIONS)
# Remove line breaks and indentation outside JSON strings to avoid embedding pretty-printing.
string(REGEX REPLACE "\r?\n[ \t]*" "" PARITY_TOOL_DEFINITIONS "${PARITY_TOOL_DEFINITIONS}")
configure_file(parity/tools_data.hpp.in tools_data.hpp @ONLY)

set(parity_window_sources parity/desktop.cpp parity/window_info.cpp parity/window_tools.cpp)
set(parity_ui_sources parity/uia_client.cpp parity/ui_tools.cpp)
set(parity_cua_sources parity/cua_tools.cpp parity/cua_input.cpp parity/cua_clipboard.cpp
    parity/cua_observe.cpp parity/cua_recording.cpp)
set(parity_locate_sources parity/locate_tools.cpp parity/paste_tools.cpp parity/image_file.cpp)
add_library(parity_tools STATIC
    action_notice.cpp
    parity/session.cpp parity/argument_redaction.cpp parity/errors.cpp parity/display.cpp parity/capture_tools.cpp
    parity/png_encoder_wic.cpp parity/pointer_tools.cpp parity/keyboard_tools.cpp
    parity/status_tools.cpp parity/change_tools.cpp parity/batch_tools.cpp
    parity/screensaver_tools.cpp
    ${parity_cua_sources}
    ${parity_window_sources} ${parity_ui_sources} ${parity_locate_sources})
set(parity_system_libraries windowscodecs ole32 oleaut32 uuid gdi32 user32 wtsapi32 secur32
    advapi32 shlwapi psapi)
target_link_libraries(parity_tools PUBLIC autogui_sdk ${parity_system_libraries} PRIVATE visual_capture)
target_compile_features(parity_tools PUBLIC cxx_std_20)
target_compile_definitions(parity_tools PRIVATE CPP_AUTOGUI_VERSION="${PROJECT_VERSION}")
# GCC 12 reports -Wrestrict and -Wmaybe-uninitialized inside libstdc++ and json.hpp at -O2.
target_compile_options(parity_tools PRIVATE -Wall -Wextra -Wpedantic -Wno-restrict -Wno-maybe-uninitialized)
target_include_directories(parity_tools PUBLIC parity "${CMAKE_CURRENT_BINARY_DIR}/deps"
    "${CMAKE_CURRENT_BINARY_DIR}")

add_executable(cppautogui-control main.cpp activity_log.cpp catalog.cpp visual_session.cpp)
target_link_libraries(cppautogui-control PRIVATE visual_capture parity_tools)
target_compile_options(cppautogui-control PRIVATE -Wall -Wextra -Wpedantic)
target_link_options(cppautogui-control PRIVATE -static -s)
target_compile_definitions(cppautogui-control PRIVATE CPP_AUTOGUI_VERSION="${PROJECT_VERSION}")
target_include_directories(cppautogui-control PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/deps")

# Stage the new Windows CLI with the original SDK libraries and headers.
# The existing Inno Setup builder accepts this layout via -DistributionRoot.
install(TARGETS cppautogui-control RUNTIME DESTINATION windows-x86_64)
install(FILES "${sdk_root}/windows-x86_64/libautogui.a" "${sdk_root}/windows-x86_64/cheat_sheet.exe"
    DESTINATION windows-x86_64)
install(DIRECTORY "${sdk_root}/include/" DESTINATION include)
install(FILES "${sdk_root}/README.md" "${sdk_root}/LICENSE.txt" "${sdk_root}/THIRD-PARTY-NOTICES.txt"
    DESTINATION .)

include(CTest)
if(BUILD_TESTING)
    add_executable(capture_test capture_test.cpp)
    target_link_libraries(capture_test PRIVATE visual_capture)
    target_link_options(capture_test PRIVATE -static)
    add_test(NAME png_and_geometry COMMAND capture_test)
    add_executable(historical_properties_test historical_properties_test.cpp activity_log.cpp
        catalog.cpp visual_session.cpp)
    target_link_libraries(historical_properties_test PRIVATE visual_capture parity_tools)
    target_link_options(historical_properties_test PRIVATE -static
        -Wl,--wrap,_ZN7autogui20make_default_backendEv
        -Wl,--wrap,_ZN10cppautogui6native6parity7Session8activateERKN7autogui6WindowERKSt8functionIFvvEE
        -Wl,--wrap,_ZNK10cppautogui6native6parity7Session6targetERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE)
    add_test(NAME historical_properties COMMAND historical_properties_test)
    set_tests_properties(historical_properties PROPERTIES ENVIRONMENT
        "AUTOGUI_OVERLAY=0;AUTOGUI_ACTION_LOG=0")
    add_executable(history_round2_test history_round2_test.cpp)
    target_link_libraries(history_round2_test PRIVATE visual_capture parity_tools)
    target_link_options(history_round2_test PRIVATE -static)
    add_test(NAME history_round2_properties COMMAND history_round2_test)
    set_tests_properties(history_round2_properties PROPERTIES ENVIRONMENT
        "AUTOGUI_OVERLAY=0;AUTOGUI_ACTION_LOG=0")
    # Tests of the whole parity library.
    foreach(name core keyboard batch observe cua)
        add_executable(parity_${name}_test parity/tests/${name}_test.cpp)
        target_link_libraries(parity_${name}_test PRIVATE parity_tools)
        target_link_options(parity_${name}_test PRIVATE -static)
        add_test(NAME parity_${name} COMMAND parity_${name}_test)
    endforeach()
    # Module tests that replace the session with stand-ins link their own sources.
    function(add_parity_module_test name)
        add_executable(parity_${name}_test parity/tests/${name}_test.cpp
            parity/tests/${name}_test_stubs.cpp ${ARGN})
        target_link_libraries(parity_${name}_test PRIVATE autogui_sdk ${parity_system_libraries})
        target_compile_features(parity_${name}_test PRIVATE cxx_std_20)
        target_include_directories(parity_${name}_test PRIVATE parity
            "${CMAKE_CURRENT_BINARY_DIR}/deps")
        target_link_options(parity_${name}_test PRIVATE -static)
        add_test(NAME parity_${name} COMMAND parity_${name}_test)
    endfunction()
    add_parity_module_test(window ${parity_window_sources} parity/display.cpp action_notice.cpp
        parity/errors.cpp)
    add_parity_module_test(ui ${parity_ui_sources} parity/errors.cpp)
    add_parity_module_test(locate ${parity_locate_sources} parity/display.cpp)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME parity_mcp COMMAND "${Python3_EXECUTABLE}" "${sdk_root}/tests/parity_mcp_smoke.py"
        $<TARGET_FILE:cppautogui-control>)
    set_tests_properties(parity_mcp PROPERTIES ENVIRONMENT "AUTOGUI_OVERLAY=0;AUTOGUI_ACTION_LOG=0")
    add_test(NAME cua_mcp COMMAND "${Python3_EXECUTABLE}" "${sdk_root}/tests/cua_mcp_smoke.py"
        $<TARGET_FILE:cppautogui-control>)
    set_tests_properties(cua_mcp PROPERTIES ENVIRONMENT "AUTOGUI_OVERLAY=0;AUTOGUI_ACTION_LOG=0")
    add_test(NAME parity_catalog COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/parity/tests/test_parity_catalog.py")
    set_tests_properties(parity_catalog PROPERTIES
        ENVIRONMENT "CPP_AUTOGUI_PARITY_CATALOG_HEADER=${CMAKE_CURRENT_BINARY_DIR}/tools_data.hpp")
    add_test(NAME tool_catalog COMMAND "${Python3_EXECUTABLE}" "${sdk_root}/tests/test_tool_catalog.py")
    add_test(NAME native_protocol COMMAND "${Python3_EXECUTABLE}" "${sdk_root}/tests/native_protocol_smoke.py"
        $<TARGET_FILE:cppautogui-control>)
    add_test(NAME history_mcp_properties COMMAND "${Python3_EXECUTABLE}" "${sdk_root}/tests/history_properties.py"
        $<TARGET_FILE:cppautogui-control> "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME screensaver_watchdog COMMAND "${Python3_EXECUTABLE}"
        "${sdk_root}/tests/screensaver_watchdog_smoke.py" $<TARGET_FILE:cppautogui-control>)
    add_test(NAME action_log COMMAND "${Python3_EXECUTABLE}" "${sdk_root}/tests/action_log_smoke.py"
        $<TARGET_FILE:cppautogui-control>)
endif()
