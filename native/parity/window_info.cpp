#include "window_info.hpp"

#include "win32.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <utility>

namespace cppautogui::native::parity {

namespace {

HWND to_hwnd(std::intptr_t value) noexcept { return reinterpret_cast<HWND>(value); }

} // namespace

// Port of rsautogui mcp/window.rs `info`.
nlohmann::json window_info(const autogui::Window& window) {
    const std::string title = window.title();
    const autogui::Rect r = window.box_rect();
    const bool active = window.is_active();
    const bool is_min = window.is_minimized();
    const bool is_max = window.is_maximized();
    return nlohmann::json{
        {"hwnd", std::to_string(window.hwnd())},
        {"title", title},
        {"rect", {{"left", r.left}, {"top", r.top}, {"width", r.width}, {"height", r.height}}},
        {"active", active},
        {"minimized", is_min},
        {"maximized", is_max}};
}

std::optional<std::pair<std::uint32_t, std::string>> process_info(std::intptr_t hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(to_hwnd(hwnd), &pid);
    if (pid == 0) {
        return std::nullopt;
    }
    auto image = win32::process_image(pid);
    if (!image) {
        return std::nullopt;
    }
    return std::make_pair(static_cast<std::uint32_t>(pid), std::move(*image));
}

std::optional<std::string> class_name(std::intptr_t hwnd) {
    std::array<wchar_t, 256> buffer{};
    const int n = GetClassNameW(to_hwnd(hwnd), buffer.data(), static_cast<int>(buffer.size()));
    if (n <= 0) {
        return std::nullopt;
    }
    return win32::utf8({buffer.data(), static_cast<std::size_t>(n)});
}

} // namespace cppautogui::native::parity
