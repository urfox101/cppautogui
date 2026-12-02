cmake_minimum_required(VERSION 3.20)
project(cppautogui VERSION 0.3.1 LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(AUTOGUI_BUILD_TESTS "Build unit and integration tests" ON)
option(AUTOGUI_ENABLE_SANITIZERS "Enable ASan + UBSan on GCC/Clang" OFF)

add_library(autogui_core STATIC
    src/types.cpp
    src/failsafe.cpp
    src/stop.cpp
    src/tween.cpp
    src/keys.cpp
    src/backend.cpp
)
add_library(autogui::core ALIAS autogui_core)

target_compile_features(autogui_core PUBLIC cxx_std_20)
target_include_directories(autogui_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

if(MSVC)
    target_compile_options(autogui_core PRIVATE /W4 /permissive-)
else()
    target_compile_options(autogui_core PRIVATE -Wall -Wextra -Wpedantic)
    if(AUTOGUI_ENABLE_SANITIZERS)
        target_compile_options(autogui_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(autogui_core PUBLIC -fsanitize=address,undefined)
    endif()
endif()

find_package(Threads REQUIRED)
target_link_libraries(autogui_core PUBLIC Threads::Threads)

if(WIN32)
    target_link_libraries(autogui_core PUBLIC user32 gdi32)
endif()

if(AUTOGUI_BUILD_TESTS)
    enable_testing()
    add_executable(test_core tests/test_core.cpp)
    target_link_libraries(test_core PRIVATE autogui::core)
    if(NOT MSVC)
        target_compile_options(test_core PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME core_tests COMMAND test_core)
endif()
