cmake_minimum_required(VERSION 3.20)
project(cppautogui VERSION 0.3.2 LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(AUTOGUI_BUILD_TESTS "Build unit and integration tests" ON)
option(AUTOGUI_BUILD_EXAMPLES "Build example binaries" ON)
option(AUTOGUI_ENABLE_SANITIZERS "Enable ASan + UBSan on GCC/Clang" OFF)
option(AUTOGUI_ENABLE_LTO "Enable Link-Time Optimization (IPO/LTO) in Release builds" OFF)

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
    if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
        target_compile_options(autogui PRIVATE -ffunction-sections -fdata-sections)
    endif()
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

function(autogui_configure_exe target_name)
    target_link_libraries(${target_name} PRIVATE autogui::autogui)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
        if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
            target_compile_options(${target_name} PRIVATE -ffunction-sections -fdata-sections)
            target_link_options(${target_name} PRIVATE -Wl,--gc-sections)
        endif()
    endif()
endfunction()

add_executable(cppautogui-control apps/autogui_cli.cpp)
autogui_configure_exe(cppautogui-control)

if(AUTOGUI_BUILD_EXAMPLES)
    add_executable(cheat_sheet examples/cheat_sheet.cpp)
    autogui_configure_exe(cheat_sheet)
endif()

if(AUTOGUI_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)
    if(ipo_supported)
        set_property(TARGET autogui cppautogui-control PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        if(AUTOGUI_BUILD_EXAMPLES)
            set_property(TARGET cheat_sheet PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        endif()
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
        autogui_configure_exe(${test_name})
        add_test(NAME ${test_name} COMMAND ${test_name})
    endforeach()
endif()

include(GNUInstallDirs)
install(TARGETS autogui cppautogui-control
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/autogui DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
