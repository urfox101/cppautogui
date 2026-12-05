#include "desktop.hpp"
#include "../action_notice.hpp"

#include "window_info.hpp"

#include <autogui/dpi.hpp>
#include <autogui/stop.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <limits>

namespace cppautogui::native::parity {

namespace {

using autogui::Error;
using autogui::ErrorCode;

std::wstring widen(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int need = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                         nullptr, 0);
    if (need <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), need);
    return out;
}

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

std::string narrow(const std::wstring& text) { return narrow(text.data(), text.size()); }

// "<message> (os error N)", the Rust io::Error display for an OS error.
std::string os_error_text(DWORD code) {
    wchar_t* raw = nullptr;
    const DWORD n = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<LPWSTR>(&raw), 0, nullptr);
    std::string text;
    if (n != 0 && raw != nullptr) {
        std::wstring message(raw, n);
        while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n' ||
                                    message.back() == L' ')) {
            message.pop_back();
        }
        text = narrow(message);
    }
    if (raw != nullptr) {
        LocalFree(raw);
    }
    if (text.empty()) {
        text = "Unknown error";
    }
    return text + " (os error " + std::to_string(code) + ")";
}

// Rust char::is_whitespace (the BMP code points it lists).
bool is_space_code(wchar_t c) {
    return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F ||
           c == 0x205F || c == 0x3000;
}

std::string trim(std::string_view text) {
    const std::wstring wide = widen(text);
    std::size_t begin = 0;
    std::size_t end = wide.size();
    while (begin < end && is_space_code(wide[begin])) {
        ++begin;
    }
    while (end > begin && is_space_code(wide[end - 1])) {
        --end;
    }
    return narrow(wide.data() + begin, end - begin);
}

// Lower-cased file name without a trailing ".exe".
std::string exe_base(std::string_view text) {
    const std::size_t cut = text.find_last_of("\\/");
    std::string name =
        desktop::to_lowercase(cut == std::string_view::npos ? text : text.substr(cut + 1));
    if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".exe") == 0) {
        name.resize(name.size() - 4);
    }
    return name;
}

std::string ascii_lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
}

class Handle {
  public:
    Handle() = default;
    explicit Handle(HANDLE h) noexcept : h_(h) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&&) = delete;
    Handle& operator=(Handle&&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return h_; }
    [[nodiscard]] bool valid() const noexcept {
        return h_ != nullptr && h_ != INVALID_HANDLE_VALUE;
    }
    void reset() noexcept {
        if (valid()) {
            CloseHandle(h_);
        }
        h_ = nullptr;
    }

  private:
    HANDLE h_{nullptr};
};

// CommandLineToArgvW-compatible quoting, as Rust's Command does.
void append_arg(std::wstring& cmd, const std::wstring& arg, bool force_quotes) {
    const bool quote =
        force_quotes || arg.empty() || arg.find_first_of(L" \t") != std::wstring::npos;
    if (quote) {
        cmd.push_back(L'"');
    }
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
        } else {
            if (c == L'"') {
                cmd.append(backslashes, L'\\');
                cmd.push_back(L'\\');
            }
            backslashes = 0;
        }
        cmd.push_back(c);
    }
    if (quote) {
        cmd.append(backslashes, L'\\');
        cmd.push_back(L'"');
    }
}

// ---- Win32 window primitives (port of src/window_win.rs) -------------------

HWND to_hwnd(std::intptr_t value) noexcept { return reinterpret_cast<HWND>(value); }

Error window_gone() { return Error(ErrorCode::WindowNotFound, "window not found"); }

// The handle must still exist and keep the process/thread identity it had
// when it was enumerated.
HWND ensure_window(const autogui::Window& window) {
    const HWND hwnd = to_hwnd(window.hwnd());
    if (hwnd == nullptr || IsWindow(hwnd) == FALSE) {
        throw window_gone();
    }
    DWORD process_id = 0;
    const DWORD thread_id = GetWindowThreadProcessId(hwnd, &process_id);
    if (process_id != window.process_id() || thread_id != window.thread_id()) {
        throw window_gone();
    }
    return hwnd;
}

Error api_error(const autogui::Window& window, const char* operation) {
    const DWORD last = GetLastError();
    try {
        (void)ensure_window(window);
    } catch (const Error&) {
        return window_gone();
    }
    return Error(ErrorCode::Input, std::string(operation) + ": " + os_error_text(last));
}

// Emergency stop chord first, then the corner fail-safe.
void check_failsafe(const autogui::WindowSettings& settings) {
    if (settings.stop_key && autogui::stop::chord_down()) {
        throw Error(ErrorCode::Stopped, "stopped by the emergency stop chord (Ctrl+Alt+F12)");
    }
    if (settings.failsafe) {
        POINT cursor{};
        {
            const autogui::DpiGuard dpi;
            if (GetCursorPos(&cursor) == FALSE) {
                throw Error(ErrorCode::Input, "GetCursorPos: " + os_error_text(GetLastError()));
            }
        }
        const autogui::Point point{static_cast<std::int32_t>(cursor.x),
                                   static_cast<std::int32_t>(cursor.y)};
        for (const autogui::Point& corner : settings.failsafe_points) {
            if (corner == point) {
                throw Error(ErrorCode::FailSafe,
                            "fail-safe triggered at corner Point { x: " + std::to_string(point.x) +
                                ", y: " + std::to_string(point.y) + " }");
            }
        }
    }
}

struct WindowSafety {
    const autogui::WindowSettings& settings;
    const std::function<void()>& check;

    void poll() const {
        if (check) {
            check();
        }
        check_failsafe(settings);
    }
};

template <class Done>
void wait_state(const autogui::Window& window, const WindowSafety& safety,
                const std::string& operation, Done&& done) {
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        safety.poll();
        if (done(ensure_window(window))) {
            return;
        }
        if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(500)) {
            throw Error(ErrorCode::Input,
                        operation + ": requested window state was not reached within 500 ms");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

bool minimized(const autogui::Window& w) { return IsIconic(ensure_window(w)) != FALSE; }
bool maximized(const autogui::Window& w) { return IsZoomed(ensure_window(w)) != FALSE; }

void request_show(const autogui::Window& window, int state) {
    const HWND hwnd = ensure_window(window);
    if (ShowWindowAsync(hwnd, state) == FALSE) {
        throw api_error(window, "ShowWindowAsync");
    }
}

void plat_restore(const autogui::Window& window, const WindowSafety& s) {
    const bool was_minimized = minimized(window);
    s.poll();
    request_show(window, SW_RESTORE);
    wait_state(window, s, "restore", [&](HWND hwnd) {
        const bool iconic = IsIconic(hwnd) != FALSE;
        const bool zoomed = IsZoomed(hwnd) != FALSE;
        // Unminimizing a previously maximized window restores maximization.
        return !iconic && (was_minimized || !zoomed);
    });
}

void plat_show(const autogui::Window& window, const WindowSafety& s) {
    s.poll();
    request_show(window, SW_SHOW);
    wait_state(window, s, "show", [](HWND hwnd) { return IsWindowVisible(hwnd) != FALSE; });
}

void ensure_restored(const autogui::Window& window, const WindowSafety& s) {
    if (minimized(window)) {
        plat_restore(window, s);
    }
    if (maximized(window)) {
        plat_restore(window, s);
    }
}

// Requests the foreground for `hwnd`. When Windows refuses because of the
// foreground lock, retries while attached to the foreground thread's input
// queue. Returns false when still refused (for example an elevated
// foreground window); the caller confirms the foreground really changed.
bool set_foreground(HWND hwnd, const WindowSafety& safety) {
    safety.poll();
    if (SetForegroundWindow(hwnd) != FALSE) {
        return true;
    }
    const HWND foreground = GetForegroundWindow();
    if (foreground == nullptr) {
        return false;
    }
    const DWORD owner = GetWindowThreadProcessId(foreground, nullptr);
    const DWORD current = GetCurrentThreadId();
    if (owner == 0 || owner == current) {
        return false;
    }
    // Attached queues can wait on another app's window procedure. Do not
    // join a queue whose foreground or target is already unresponsive.
    const auto responds = [](HWND window) {
        constexpr UINT timeout_ms = 200;
        return SendMessageTimeoutW(window, WM_NULL, 0, 0,
                                   SMTO_BLOCK | SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT,
                                   timeout_ms, nullptr) != 0;
    };
    if (!responds(foreground) || !responds(hwnd) || GetForegroundWindow() != foreground) {
        return GetForegroundWindow() == hwnd;
    }
    safety.poll();
    // Stdio MCP threads may not have a Windows message queue yet.
    MSG message{};
    PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
    if (AttachThreadInput(current, owner, TRUE) == FALSE) {
        return false;
    }
    struct DetachInput {
        DWORD current;
        DWORD owner;
        ~DetachInput() { AttachThreadInput(current, owner, FALSE); }
    } detach{current, owner};
    safety.poll();
    // While attached, SetForegroundWindow is normally still refused, but
    // BringWindowToTop activates the window as the foreground thread would.
    if (SetForegroundWindow(hwnd) != FALSE) {
        return true;
    }
    safety.poll();
    return BringWindowToTop(hwnd) != FALSE;
}

void plat_activate(const autogui::Window& window, const WindowSafety& s) {
    const HWND hwnd = ensure_window(window);
    if (minimized(window)) {
        plat_restore(window, s);
    }
    if (IsWindowVisible(hwnd) == FALSE) {
        plat_show(window, s);
    }
    if (GetForegroundWindow() == hwnd) {
        return;
    }
    if (!set_foreground(hwnd, s)) {
        throw Error(ErrorCode::PermissionDenied, "SetForegroundWindow");
    }
    // Cross-thread activation can be asynchronous.
    try {
        wait_state(window, s, "SetForegroundWindow",
                   [](HWND h) { return GetForegroundWindow() == h; });
    } catch (const Error& e) {
        if (e.code() == ErrorCode::Input) {
            throw Error(ErrorCode::PermissionDenied, "SetForegroundWindow");
        }
        throw;
    }
}

void plat_maximize(const autogui::Window& window, const WindowSafety& s) {
    request_show(window, SW_MAXIMIZE);
    wait_state(window, s, "maximize", [](HWND h) { return IsZoomed(h) != FALSE; });
}

void plat_minimize(const autogui::Window& window, const WindowSafety& s) {
    request_show(window, SW_MINIMIZE);
    wait_state(window, s, "minimize", [](HWND h) { return IsIconic(h) != FALSE; });
}

void plat_hide(const autogui::Window& window, const WindowSafety& s) {
    request_show(window, SW_HIDE);
    wait_state(window, s, "hide", [](HWND h) { return IsWindowVisible(h) == FALSE; });
}

void plat_close(const autogui::Window& window) {
    const HWND hwnd = ensure_window(window);
    // A close request may be vetoed by the app's save prompt.
    if (PostMessageW(hwnd, WM_CLOSE, 0, 0) == FALSE) {
        throw api_error(window, "PostMessageW(WM_CLOSE)");
    }
}

void plat_move(const autogui::Window& window, const WindowSafety& s,
               std::int32_t left, std::int32_t top) {
    const autogui::DpiGuard dpi;
    ensure_restored(window, s);
    const autogui::Rect current = window.box_rect();
    s.poll();
    const HWND hwnd = ensure_window(window);
    if (SetWindowPos(hwnd, HWND_TOP, left, top, current.width, current.height,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS) == FALSE) {
        throw api_error(window, "SetWindowPos(move)");
    }
    wait_state(window, s, "move", [&](HWND) {
        const autogui::Rect now = window.box_rect();
        return now.left == left && now.top == top;
    });
}

void plat_resize(const autogui::Window& window, const WindowSafety& s,
                 std::int32_t width, std::int32_t height) {
    if (width <= 0 || height <= 0) {
        throw Error(ErrorCode::InvalidArgument, "window width and height must be positive");
    }
    const autogui::DpiGuard dpi;
    ensure_restored(window, s);
    const autogui::Rect current = window.box_rect();
    s.poll();
    const HWND hwnd = ensure_window(window);
    if (SetWindowPos(hwnd, HWND_TOP, current.left, current.top, width, height,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS) == FALSE) {
        throw api_error(window, "SetWindowPos(resize)");
    }
    wait_state(window, s, "resize (application size constraints may apply)", [&](HWND) {
        const autogui::Rect now = window.box_rect();
        return now.width == width && now.height == height;
    });
}

// Public Window wrappers: safety check, platform op, safety check + pause.
template <class Op>
void mutate(const WindowSafety& s, Op&& op) {
    s.poll();
    op();
    s.poll();
    if (s.settings.pause.count() != 0) {
        std::this_thread::sleep_for(s.settings.pause);
        s.poll();
    }
}

bool contained_in(const autogui::Rect& inner, const autogui::Rect& outer) {
    if (inner.width <= 0 || inner.height <= 0) {
        return false;
    }
    const auto l = static_cast<std::int64_t>(inner.left);
    const auto t = static_cast<std::int64_t>(inner.top);
    return l >= outer.left && t >= outer.top &&
           l + inner.width <= static_cast<std::int64_t>(outer.left) + outer.width &&
           t + inner.height <= static_cast<std::int64_t>(outer.top) + outer.height;
}

// Rust Path::is_absolute on Windows: drive + root, or a UNC/device prefix.
bool is_absolute_windows(std::string_view path) {
    const auto sep = [](char c) { return c == '\\' || c == '/'; };
    if (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 &&
        path[1] == ':' && sep(path[2])) {
        return true;
    }
    return path.size() >= 2 && sep(path[0]) && sep(path[1]);
}

} // namespace

namespace desktop {

bool is_blank(std::string_view text) { return trim(text).empty(); }

std::string to_lowercase(std::string_view utf8) {
    std::wstring wide = widen(utf8);
    if (!wide.empty()) {
        CharLowerBuffW(wide.data(), static_cast<DWORD>(wide.size()));
    }
    return narrow(wide);
}

WaitState parse_wait_state(std::string_view text) {
    const std::string lower = ascii_lower(std::string(text));
    if (lower == "present") {
        return WaitState::Present;
    }
    if (lower == "absent") {
        return WaitState::Absent;
    }
    if (lower == "foreground") {
        return WaitState::Foreground;
    }
    throw Error(ErrorCode::InvalidArgument, "state must be present, absent or foreground");
}

bool process_matches(std::string_view actual, std::string_view wanted) {
    const std::string want = exe_base(trim(wanted));
    return !want.empty() && exe_base(actual) == want;
}

bool filter_matches(const WindowFilter& f, std::string_view title,
                    const std::optional<std::string>& process, bool is_foreground) {
    if (f.titled_only && trim(title).empty()) {
        return false;
    }
    if (f.foreground && !is_foreground) {
        return false;
    }
    if (f.title && !f.title->empty() &&
        to_lowercase(title).find(to_lowercase(*f.title)) == std::string::npos) {
        return false;
    }
    if (f.process) {
        return process.has_value() && process_matches(*process, *f.process);
    }
    return true;
}

std::vector<autogui::Window> list(const autogui::WindowSettings& settings, const WindowFilter& f) {
    std::vector<autogui::Window> base = autogui::Window::all_windows(settings);
    std::optional<std::intptr_t> active;
    if (f.foreground) {
        if (const auto window = autogui::Window::active_window(settings)) {
            active = window->hwnd();
        }
    }
    std::vector<autogui::Window> out;
    for (const autogui::Window& window : base) {
        if (is_action_notice_window(static_cast<std::uintptr_t>(window.hwnd()))) {
            continue;
        }
        std::string title;
        try {
            title = window.title();
        } catch (const Error& e) {
            if (e.code() == ErrorCode::WindowNotFound) {
                continue;
            }
            throw;
        }
        std::optional<std::string> process;
        if (f.process) {
            if (const auto info = process_info(window.hwnd())) {
                process = info->second;
            }
        }
        if (filter_matches(f, title, process, active && *active == window.hwnd())) {
            out.push_back(window);
        }
    }
    return out;
}

Error timed_out() { return Error(ErrorCode::Io, "timed out waiting for window state"); }

std::vector<autogui::Window> wait(const autogui::WindowSettings& settings, const WindowFilter& f,
                                  WaitState state, std::chrono::nanoseconds timeout,
                                  const std::function<void()>& check, const Timing& timing) {
    return poll<autogui::Window>(
        state, timeout, kPollInterval, check,
        [&](bool foreground) {
            WindowFilter filter = f;
            filter.foreground = foreground;
            return list(settings, filter);
        },
        timing);
}

bool local_drive_path(std::string_view path) {
    return path.size() > 3 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 &&
           path[1] == ':' && (path[2] == '\\' || path[2] == '/') &&
           path.substr(2).find(':') == std::string_view::npos;
}

void validate(const Launch& l) {
    if (l.path.empty() || l.path.find('\0') != std::string::npos) {
        throw Error(ErrorCode::InvalidArgument, "path must be a non-empty string");
    }
    if (!is_absolute_windows(l.path)) {
        throw Error(ErrorCode::InvalidArgument, "path must be absolute");
    }
    if (!local_drive_path(l.path)) {
        throw Error(ErrorCode::InvalidArgument,
                    "path must be on a local drive letter (no UNC, device or stream paths)");
    }
    const std::filesystem::path path{widen(l.path)};
    if (ascii_lower(narrow(path.extension().wstring())) != ".exe") {
        throw Error(ErrorCode::InvalidArgument, "only .exe files may be launched");
    }
    if (l.args.size() > kMaxArgs) {
        throw Error(ErrorCode::InvalidArgument, "at most 32 arguments");
    }
    for (const std::string& arg : l.args) {
        if (arg.find('\0') != std::string::npos) {
            throw Error(ErrorCode::InvalidArgument, "arguments must not contain NUL");
        }
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        throw Error(ErrorCode::InvalidArgument, "executable does not exist");
    }
    if (l.cwd) {
        const bool bad_cwd =
            l.cwd->find('\0') != std::string::npos || !is_absolute_windows(*l.cwd) ||
            !std::filesystem::is_directory(std::filesystem::path{widen(*l.cwd)}, ec);
        if (bad_cwd) {
            throw Error(ErrorCode::InvalidArgument, "cwd must be an existing absolute directory");
        }
    }
}

bool launch_allowed() {
    const char* value = std::getenv(kLaunchEnv);
    return value != nullptr && std::string_view(value) == "1";
}

std::uint32_t launch(const Launch& l, const std::function<void()>& check) {
    return launch_with(l, launch_allowed(), check);
}

std::uint32_t launch_with(const Launch& l, bool allowed, const std::function<void()>& check) {
    if (!allowed) {
        throw Error(ErrorCode::PermissionDenied, "app_launch disabled; set AUTOGUI_ALLOW_LAUNCH=1");
    }
    validate(l);

    const std::wstring program = widen(l.path);
    std::wstring command;
    append_arg(command, program, true);
    for (const std::string& arg : l.args) {
        command.push_back(L' ');
        append_arg(command, widen(arg), false);
    }
    command.push_back(L'\0');
    const std::wstring cwd = l.cwd ? widen(*l.cwd) : std::wstring{};

    // Null stdio, as Rust's Stdio::null().
    SECURITY_ATTRIBUTES inheritable{};
    inheritable.nLength = sizeof(inheritable);
    inheritable.bInheritHandle = TRUE;
    const Handle in(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    const Handle out(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    const Handle err(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!in.valid() || !out.valid() || !err.valid()) {
        throw Error(ErrorCode::Io, os_error_text(GetLastError()));
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = in.get();
    startup.hStdOutput = out.get();
    startup.hStdError = err.get();
    PROCESS_INFORMATION info{};
    if (check) {
        check();
    }
    if (CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE,
                       CREATE_UNICODE_ENVIRONMENT, nullptr, cwd.empty() ? nullptr : cwd.c_str(),
                       &startup, &info) == FALSE) {
        throw Error(ErrorCode::Io, os_error_text(GetLastError()));
    }
    // Closing the handles neither waits for nor kills the child.
    const Handle process(info.hProcess);
    const Handle thread(info.hThread);
    return static_cast<std::uint32_t>(info.dwProcessId);
}

void apply_action(const autogui::Window& window, const autogui::WindowSettings& settings,
                  std::string_view action,
                  std::optional<std::pair<std::int32_t, std::int32_t>> pair,
                  const std::function<void()>& check) {
    const WindowSafety s{settings, check};
    if (action != "move" && action != "resize" && pair) {
        throw Error(ErrorCode::InvalidArgument, "only move/resize accept coordinates");
    }
    if (action == "inspect") {
        (void)window.title();
    } else if (action == "activate") {
        mutate(s, [&] { plat_activate(window, s); });
    } else if (action == "minimize") {
        mutate(s, [&] { plat_minimize(window, s); });
    } else if (action == "maximize") {
        mutate(s, [&] { plat_maximize(window, s); });
    } else if (action == "restore") {
        mutate(s, [&] { plat_restore(window, s); });
    } else if (action == "hide") {
        mutate(s, [&] { plat_hide(window, s); });
    } else if (action == "show") {
        mutate(s, [&] { plat_show(window, s); });
    } else if (action == "close") {
        mutate(s, [&] { plat_close(window); });
    } else if (action == "move" || action == "resize") {
        if (!pair) {
            throw Error(ErrorCode::InvalidArgument, "move/resize require two integers");
        }
        if (action == "move") {
            mutate(s, [&] { plat_move(window, s, pair->first, pair->second); });
        } else {
            mutate(s, [&] { plat_resize(window, s, pair->first, pair->second); });
        }
    } else {
        throw Error(ErrorCode::InvalidArgument, "unknown window action");
    }
}

void move_window_into(const autogui::Window& window, const autogui::WindowSettings& settings,
                      const autogui::Rect& bounds, const std::function<void()>& validate_display,
                      const std::function<void()>& check) {
    const WindowSafety s{settings, check};
    validate_display();
    if (bounds.width < 64 || bounds.height < 64) {
        throw Error(ErrorCode::InvalidArgument, "display is too small for a window");
    }
    s.poll();
    if (window.is_minimized()) {
        mutate(s, [&] { plat_restore(window, s); });
    }
    if (window.is_maximized()) {
        mutate(s, [&] { plat_restore(window, s); });
    }
    const autogui::Rect old = window.box_rect();
    const std::int32_t width = std::min(old.width, bounds.width - 32);
    const std::int32_t height = std::min(old.height, bounds.height - 32);
    constexpr std::int64_t kMargin = 16;
    const std::int64_t left = static_cast<std::int64_t>(bounds.left) + kMargin;
    const std::int64_t top = static_cast<std::int64_t>(bounds.top) + kMargin;
    if (left > std::numeric_limits<std::int32_t>::max() ||
        top > std::numeric_limits<std::int32_t>::max()) {
        throw Error(ErrorCode::InvalidArgument, "display coordinate overflow");
    }
    s.poll();
    validate_display();
    if (old.width != width || old.height != height) {
        mutate(s, [&] { plat_resize(window, s, width, height); });
        s.poll();
        validate_display();
    }
    mutate(s, [&] {
        plat_move(window, s, static_cast<std::int32_t>(left), static_cast<std::int32_t>(top));
    });
    validate_display();
    if (!contained_in(window.box_rect(), bounds)) {
        throw Error(ErrorCode::Input,
                    "app could not fit on the selected display; inspect its actual position and "
                    "minimum size");
    }
}

} // namespace desktop
} // namespace cppautogui::native::parity
