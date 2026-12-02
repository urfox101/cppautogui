cmake_minimum_required(VERSION 3.24)
project(cppautogui_visual VERSION 0.3.3 LANGUAGES CXX)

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

add_library(visual_capture STATIC capture.cpp)
target_link_libraries(visual_capture PUBLIC autogui_sdk windowscodecs ole32 crypt32 uuid gdi32 user32)
target_compile_features(visual_capture PUBLIC cxx_std_20)
target_compile_options(visual_capture PRIVATE -Wall -Wextra -Wpedantic)

add_executable(cppautogui-control main.cpp catalog.cpp visual_session.cpp)
target_link_libraries(cppautogui-control PRIVATE visual_capture)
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
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME tool_catalog COMMAND "${Python3_EXECUTABLE}" "${sdk_root}/tests/test_tool_catalog.py")
    add_test(NAME native_protocol COMMAND "${Python3_EXECUTABLE}" "${sdk_root}/tests/native_protocol_smoke.py"
        $<TARGET_FILE:cppautogui-control>)
endif()
