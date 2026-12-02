cmake_minimum_required(VERSION 3.20)
project(cppautogui VERSION 0.3.1 LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(AUTOGUI_BUILD_TESTS "Build unit and integration tests" ON)
option(AUTOGUI_BUILD_EXAMPLES "Build example binaries" ON)
option(AUTOGUI_ENABLE_SANITIZERS "Enable ASan + UBSan on GCC/Clang" OFF)

add_library(autogui STATIC
    src/types.cpp
    src/failsafe.cpp
    src/stop.cpp
    src/tween.cpp
    src/keys.cpp
    src/backend.cpp
    src/diff.cpp
    src/locate.cpp
    src/fft_locate.cpp
    src/dpi.cpp
    src/clipboard.cpp
    src/window.cpp
    src/gui.cpp
    src/uia.cpp
    src/mcp_server.cpp
    src/action_log.cpp
    src/mcp_session.cpp
)
add_library(autogui::autogui ALIAS autogui)

target_compile_features(autogui PUBLIC cxx_std_20)
target_include_directories(autogui
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

if(MSVC)
    target_compile_options(autogui PRIVATE /W4 /permissive-)
else()
    target_compile_options(autogui PRIVATE -Wall -Wextra -Wpedantic)
    if(AUTOGUI_ENABLE_SANITIZERS)
        target_compile_options(autogui PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(autogui PUBLIC -fsanitize=address,undefined)
    endif()
endif()

find_package(Threads REQUIRED)
target_link_libraries(autogui PUBLIC Threads::Threads)

if(WIN32)
    target_link_libraries(autogui PUBLIC user32 gdi32 ole32 oleaut32)
endif()

add_executable(cppautogui-control apps/autogui_cli.cpp)
target_link_libraries(cppautogui-control PRIVATE autogui::autogui)
if(MSVC)
    target_compile_options(cppautogui-control PRIVATE /W4 /permissive-)
else()
    target_compile_options(cppautogui-control PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(AUTOGUI_BUILD_EXAMPLES)
    add_executable(cheat_sheet examples/cheat_sheet.cpp)
    target_link_libraries(cheat_sheet PRIVATE autogui::autogui)
    if(MSVC)
        target_compile_options(cheat_sheet PRIVATE /W4 /permissive-)
    else()
        target_compile_options(cheat_sheet PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(AUTOGUI_BUILD_TESTS)
    enable_testing()
    foreach(test_name IN ITEMS
        test_core
        test_vision
        test_fft_locate
        test_gui
        test_uia
        test_mcp
        test_mcp_session
    )
        add_executable(${test_name} tests/${test_name}.cpp)
        target_link_libraries(${test_name} PRIVATE autogui::autogui)
        if(MSVC)
            target_compile_options(${test_name} PRIVATE /W4 /permissive-)
        else()
            target_compile_options(${test_name} PRIVATE -Wall -Wextra -Wpedantic)
        endif()
        add_test(NAME ${test_name} COMMAND ${test_name})
    endforeach()
endif()
