#pragma once
// Agent-layer desktop helpers: window discovery filters, window waiting,
// window actions and guarded application launch. Port of rsautogui
// crates/control/src/desktop.rs, commands/window.rs and commands/display.rs
// (commit 3e52013). Helpers never print; callers format results.

#include <autogui/error.hpp>
#include <autogui/types.hpp>
#include <autogui/window.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace cppautogui::native::parity::desktop {

// Env var that must be exactly "1" before an application may be launched.
inline constexpr const char* kLaunchEnv = "AUTOGUI_ALLOW_LAUNCH";
inline constexpr std::chrono::milliseconds kPollInterval{100};
inline constexpr std::size_t kMaxArgs = 32;

struct WindowFilter {
    // Case-insensitive title substring; nullopt or empty means any title.
    std::optional<std::string> title{};
    // Executable base name, case-insensitive; ".exe" may be omitted.
    std::optional<std::string> process{};
    bool foreground{false};     // only the foreground window
    bool titled_only{false};    // only windows with a non-empty title

    bool operator==(const WindowFilter&) const = default;
};

enum class WaitState { Present, Absent, Foreground };

// Case-insensitive; throws InvalidArgument for anything else.
[[nodiscard]] WaitState parse_wait_state(std::string_view text);

struct Launch {
    std::string path{};
    std::vector<std::string> args{};
    std::optional<std::string> cwd{};

    bool operator==(const Launch&) const = default;
};

// Injectable time source so polling tests need no real time.
struct Timing {
    std::function<std::chrono::steady_clock::time_point()> now = [] {
        return std::chrono::steady_clock::now();
    };
    std::function<void(std::chrono::nanoseconds)> sleep = [](std::chrono::nanoseconds d) {
        std::this_thread::sleep_for(d);
    };
};

// Lower-cases like Rust str::to_lowercase (Unicode aware); input is UTF-8.
[[nodiscard]] std::string to_lowercase(std::string_view utf8);

// True when the text is empty or only Unicode whitespace (Rust trim().is_empty()).
[[nodiscard]] bool is_blank(std::string_view text);

// Case-insensitive executable name match; "notepad" matches "Notepad.EXE".
[[nodiscard]] bool process_matches(std::string_view actual, std::string_view wanted);

// Pure filter predicate. `process` is the executable path/name when known.
[[nodiscard]] bool filter_matches(const WindowFilter& filter, std::string_view title,
                                  const std::optional<std::string>& process, bool is_foreground);

// Visible windows matching the filter. Windows that vanish mid-scan are skipped.
[[nodiscard]] std::vector<autogui::Window> list(const autogui::WindowSettings& settings,
                                                const WindowFilter& filter);

// The error a wait raises when the state is not reached in time.
[[nodiscard]] autogui::Error timed_out();

// Polling core. probe(foreground_required) returns the current matches.
// Absent succeeds when nothing matches; the others when something does.
// Throws timed_out() (ErrorCode::Io) once `timeout` elapsed; `check` is
// called before every probe.
template <class T, class Probe>
std::vector<T> poll(WaitState state, std::chrono::nanoseconds timeout,
                    std::chrono::nanoseconds interval, const std::function<void()>& check,
                    Probe&& probe, const Timing& timing = {}) {
    const auto start = timing.now();
    for (;;) {
        if (check) {
            check();
        }
        std::vector<T> found = probe(state == WaitState::Foreground);
        const bool done = state == WaitState::Absent ? found.empty() : !found.empty();
        if (done) {
            return found;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(timing.now() - start);
        if (elapsed >= timeout) {
            throw timed_out();
        }
        timing.sleep(std::min(interval, timeout - elapsed));
    }
}

// Waits until windows matching `filter` reach `state`. Absent returns an empty list.
[[nodiscard]] std::vector<autogui::Window>
wait(const autogui::WindowSettings& settings, const WindowFilter& filter, WaitState state,
     std::chrono::nanoseconds timeout, const std::function<void()>& check,
     const Timing& timing = {});

// Validates a launch request without touching the OS beyond file metadata.
void validate(const Launch& launch);
// True for plain `X:\...` paths (no UNC, device namespaces or streams).
[[nodiscard]] bool local_drive_path(std::string_view path);
[[nodiscard]] bool launch_allowed();
// Starts the program (no shell, null stdio, not waited). Returns the pid.
[[nodiscard]] std::uint32_t launch(const Launch& launch, const std::function<void()>& check = {});
[[nodiscard]] std::uint32_t launch_with(const Launch& launch, bool allowed,
                                      const std::function<void()>& check = {});

// Port of commands/window.rs apply(): inspect, activate, minimize, maximize,
// restore, hide, show, close, move, resize. `settings` supplies the stop key,
// corner fail-safe and pause (as the Rust Window carries them).
void apply_action(const autogui::Window& window, const autogui::WindowSettings& settings,
                  std::string_view action, std::optional<std::pair<std::int32_t, std::int32_t>> pair,
                  const std::function<void()>& check = {});

// Port of commands/display.rs move_window(): places the window inside
// `bounds` (a display's rectangle). `validate_display` re-checks that the
// display still exists and throws otherwise.
void move_window_into(const autogui::Window& window, const autogui::WindowSettings& settings,
                      const autogui::Rect& bounds, const std::function<void()>& validate_display,
                      const std::function<void()>& check);

} // namespace cppautogui::native::parity::desktop
