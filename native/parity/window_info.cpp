#include "window_info.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <memory>

namespace cppautogui::native::parity {

namespace {

struct HandleCloser {
    void operator()(void* handle) const noexcept {
        if (handle != nullptr) {
            CloseHandle(static_cast<HANDLE>(handle));
        }
    }
};
using OwnedHandle = std::unique_ptr<void, HandleCloser>;

// UTF-16 to UTF-8; invalid units become U+FFFD like Rust's from_utf16_lossy.
std::string narrow(const wchar_t* text, std::size_t length) {
    if (length == 0) {
        return {};
    }
    const int need = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), nullptr, 0,
                                         nullptr, nullptr);
    if (need <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), out.data(), need, nullptr,
                        nullptr);
    return out;
}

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
    const OwnedHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) {
        return std::nullopt;
    }
    std::wstring buffer(512, L'\0');
    DWORD len = static_cast<DWORD>(buffer.size());
    bool ok = QueryFullProcessImageNameW(process.get(), 0, buffer.data(), &len) != FALSE;
    if (!ok && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        buffer.assign(32768, L'\0');
        len = static_cast<DWORD>(buffer.size());
        ok = QueryFullProcessImageNameW(process.get(), 0, buffer.data(), &len) != FALSE;
    }
    if (!ok || len == 0) {
        return std::nullopt;
    }
    return std::make_pair(static_cast<std::uint32_t>(pid), narrow(buffer.data(), len));
}

std::optional<std::string> class_name(std::intptr_t hwnd) {
    std::array<wchar_t, 256> buffer{};
    const int n = GetClassNameW(to_hwnd(hwnd), buffer.data(), static_cast<int>(buffer.size()));
    if (n <= 0) {
        return std::nullopt;
    }
    return narrow(buffer.data(), static_cast<std::size_t>(n));
}

} // namespace cppautogui::native::parity
