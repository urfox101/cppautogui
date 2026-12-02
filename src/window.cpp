#include "autogui/window.hpp"

#include <algorithm>
#include <thread>

#include "autogui/dpi.hpp"
#include "autogui/error.hpp"
#include "autogui/stop.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace autogui {

Window::Window(std::intptr_t hwnd, std::uint32_t process_id, std::uint32_t thread_id,
               WindowSettings settings)
    : hwnd_(hwnd), process_id_(process_id), thread_id_(thread_id), settings_(std::move(settings)) {}

void Window::check_safety() const {
    if (settings_.stop_key && stop::chord_down()) {
        throw Error(ErrorCode::Stopped, "stopped by emergency stop chord (Ctrl+Alt+F12)");
    }
#ifdef _WIN32
    if (settings_.failsafe) {
        POINT pt{};
        if (GetCursorPos(&pt) != 0) {
            const Point pos{static_cast<std::int32_t>(pt.x), static_cast<std::int32_t>(pt.y)};
            if (std::find(settings_.failsafe_points.begin(), settings_.failsafe_points.end(),
                          pos) != settings_.failsafe_points.end()) {
                throw Error(ErrorCode::FailSafe, "fail-safe triggered at corner");
            }
        }
    }
#endif
}

void Window::after_mutation() const {
    check_safety();
    if (settings_.pause.count() > 0) {
        std::this_thread::sleep_for(settings_.pause);
    }
}

#ifdef _WIN32
namespace {

HWND ensure_hwnd(std::intptr_t raw, std::uint32_t expected_pid, std::uint32_t expected_tid) {
    auto* hwnd = reinterpret_cast<HWND>(raw);
    if (hwnd == nullptr || IsWindow(hwnd) == 0) {
        throw Error(ErrorCode::WindowNotFound, "window no longer exists");
    }
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid != expected_pid || tid != expected_tid) {
        throw Error(ErrorCode::WindowNotFound, "window handle was recycled");
    }
    return hwnd;
}

std::optional<Rect> rect_raw(HWND hwnd) noexcept {
    RECT r{};
    if (GetWindowRect(hwnd, &r) == 0) {
        return std::nullopt;
    }
    return Rect{r.left, r.top, r.right - r.left, r.bottom - r.top};
}

struct EnumContext {
    std::vector<Window>* out;
    const WindowSettings* settings;
};

BOOL CALLBACK enum_windows_proc(HWND hwnd, LPARAM lparam) noexcept {
    if (IsWindowVisible(hwnd) == 0) {
        return TRUE;
    }
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || tid == 0) {
        return TRUE;
    }
    // Reuse caller's single DpiGuard via rect_raw (avoids per-window DPI syscalls).
    const auto r = rect_raw(hwnd);
    if (!r || r->width <= 0 || r->height <= 0) {
        return TRUE;
    }
    auto* ctx = reinterpret_cast<EnumContext*>(lparam);
    try {
        ctx->out->emplace_back(reinterpret_cast<std::intptr_t>(hwnd), pid, tid, *ctx->settings);
    } catch (...) {
        return FALSE;
    }
    return TRUE;
}

} // namespace

std::string Window::title() const {
    HWND hwnd = ensure_hwnd(hwnd_, process_id_, thread_id_);
    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) {
        return {};
    }
    std::vector<wchar_t> buf(static_cast<std::size_t>(len) + 1U, L'\0');
    const int read = GetWindowTextW(hwnd, buf.data(), static_cast<int>(buf.size()));
    if (read <= 0) {
        return {};
    }
    const int utf8_len =
        WideCharToMultiByte(CP_UTF8, 0, buf.data(), read, nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(utf8_len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, buf.data(), read, out.data(), utf8_len, nullptr, nullptr);
    return out;
}

Rect Window::box_rect() const {
    DpiGuard dpi;
    HWND hwnd = ensure_hwnd(hwnd_, process_id_, thread_id_);
    const auto r = rect_raw(hwnd);
    if (!r) {
        throw Error(ErrorCode::WindowNotFound, "GetWindowRect failed");
    }
    return *r;
}

bool Window::is_minimized() const {
    return IsIconic(ensure_hwnd(hwnd_, process_id_, thread_id_)) != 0;
}
bool Window::is_maximized() const {
    return IsZoomed(ensure_hwnd(hwnd_, process_id_, thread_id_)) != 0;
}
bool Window::is_active() const {
    return GetForegroundWindow() == ensure_hwnd(hwnd_, process_id_, thread_id_);
}

void Window::activate() const {
    check_safety();
    HWND hwnd = ensure_hwnd(hwnd_, process_id_, thread_id_);
    if (IsIconic(hwnd) != 0) {
        ShowWindowAsync(hwnd, SW_RESTORE);
    }
    if (SetForegroundWindow(hwnd) == 0) {
        throw Error(ErrorCode::PermissionDenied, "SetForegroundWindow denied");
    }
    after_mutation();
}

void Window::maximize() const {
    check_safety();
    ShowWindowAsync(ensure_hwnd(hwnd_, process_id_, thread_id_), SW_MAXIMIZE);
    after_mutation();
}

void Window::minimize() const {
    check_safety();
    ShowWindowAsync(ensure_hwnd(hwnd_, process_id_, thread_id_), SW_MINIMIZE);
    after_mutation();
}

void Window::restore() const {
    check_safety();
    ShowWindowAsync(ensure_hwnd(hwnd_, process_id_, thread_id_), SW_RESTORE);
    after_mutation();
}

void Window::close() const {
    check_safety();
    if (PostMessageW(ensure_hwnd(hwnd_, process_id_, thread_id_), WM_CLOSE, 0, 0) == 0) {
        throw Error(ErrorCode::Input, "PostMessageW(WM_CLOSE) failed");
    }
    after_mutation();
}

void Window::move_to(std::int32_t left, std::int32_t top) const {
    check_safety();
    DpiGuard dpi;
    HWND hwnd = ensure_hwnd(hwnd_, process_id_, thread_id_);
    const Rect r = box_rect();
    if (SetWindowPos(hwnd, HWND_TOP, left, top, r.width, r.height,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS) == 0) {
        throw Error(ErrorCode::Input, "SetWindowPos(move) failed");
    }
    after_mutation();
}

void Window::resize_to(std::int32_t width, std::int32_t height) const {
    if (width <= 0 || height <= 0) {
        throw Error(ErrorCode::InvalidArgument, "window width and height must be positive");
    }
    check_safety();
    DpiGuard dpi;
    HWND hwnd = ensure_hwnd(hwnd_, process_id_, thread_id_);
    const Rect r = box_rect();
    if (SetWindowPos(hwnd, HWND_TOP, r.left, r.top, width, height,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS) == 0) {
        throw Error(ErrorCode::Input, "SetWindowPos(resize) failed");
    }
    after_mutation();
}

std::vector<Window> Window::all_windows(const WindowSettings& settings) {
    DpiGuard dpi;
    std::vector<Window> out;
    EnumContext ctx{&out, &settings};
    if (EnumWindows(enum_windows_proc, reinterpret_cast<LPARAM>(&ctx)) == 0) {
        throw Error(ErrorCode::Input, "EnumWindows failed");
    }
    return out;
}

std::optional<Window> Window::active_window(const WindowSettings& settings) {
    HWND hwnd = GetForegroundWindow();
    if (hwnd == nullptr) {
        return std::nullopt;
    }
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || tid == 0) {
        return std::nullopt;
    }
    return Window(reinterpret_cast<std::intptr_t>(hwnd), pid, tid, settings);
}

#else
std::string Window::title() const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
Rect Window::box_rect() const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
bool Window::is_minimized() const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
bool Window::is_maximized() const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
bool Window::is_active() const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
void Window::activate() const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
void Window::maximize() const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
void Window::minimize() const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
void Window::restore() const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
void Window::close() const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
void Window::move_to(std::int32_t, std::int32_t) const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
void Window::resize_to(std::int32_t, std::int32_t) const {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
std::vector<Window> Window::all_windows(const WindowSettings&) {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
std::optional<Window> Window::active_window(const WindowSettings&) {
    throw Error(ErrorCode::UnsupportedPlatform, "window control is implemented on Windows only");
}
#endif

} // namespace autogui
