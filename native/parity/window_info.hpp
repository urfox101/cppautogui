#pragma once
// Window description helpers shared by the window and UI tools.
// Port of rsautogui mcp/window.rs `info` and desktop.rs process_info/class_name.

#include <autogui/window.hpp>

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace cppautogui::native::parity {

// {"hwnd","title","rect","active","minimized","maximized"}. Throws
// autogui::Error(WindowNotFound, ...) when the window is gone.
nlohmann::json window_info(const autogui::Window& window);

// Process id and full image path of the window's owner; nullopt on any failure.
std::optional<std::pair<std::uint32_t, std::string>> process_info(std::intptr_t hwnd);

// Window class name; nullopt on any failure.
std::optional<std::string> class_name(std::intptr_t hwnd);

} // namespace cppautogui::native::parity
