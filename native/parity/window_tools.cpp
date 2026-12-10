// Window tools: windows_list, window_wait, app_launch, window_control and
// window_to_display. Port of rsautogui crates/control/src/mcp/window.rs
// (commit 3e52013).

#include "desktop.hpp"
#include "errors.hpp"
#include "session.hpp"
#include "util.hpp"
#include "window_info.hpp"

#include <cmath>
#include <initializer_list>
#include <stdexcept>
#include <tuple>

namespace cppautogui::native::parity {

namespace {

using autogui::Error;
using autogui::ErrorCode;

constexpr const char* kCoordinates =
    "windows desktop physical pixels; origin at primary top-left";

// ---- argument decoding (serde deny_unknown_fields equivalents) --------------

[[noreturn]] void bad_arguments(const std::string& detail) {
    throw Error(ErrorCode::InvalidArgument, "invalid tool arguments: " + detail);
}

// Checks the object and its field names, then runs `read`; the Rust window
// tools report decoding failures as InvalidArgument errors. `read` returns a
// braced tuple so the getters run, and fail, in field order.
template <class Read>
auto decode(const json& args, std::string_view type, std::initializer_list<std::string_view> fields,
            Read read) {
    try {
        return read(Args(args, fields, type));
    } catch (const std::invalid_argument& e) {
        throw Error(ErrorCode::InvalidArgument, e.what());
    }
}

// A required string; null counts as missing here.
std::string req_string(const Args& a, std::string_view key) {
    auto v = a.opt_string(key);
    if (!v) {
        invalid_arguments("missing field `" + std::string(key) + "`");
    }
    return std::move(*v);
}

// ---- shared helpers ---------------------------------------------------------

desktop::WindowFilter window_filter(std::optional<std::string> title,
                                    std::optional<std::string> process, bool foreground,
                                    bool titled_only) {
    if ((title && count_chars(*title) > 256) || (process && count_chars(*process) > 260)) {
        throw Error(ErrorCode::InvalidArgument, "title/process filter is too long");
    }
    return desktop::WindowFilter{std::move(title), std::move(process), foreground, titled_only};
}

std::chrono::nanoseconds wait_timeout(std::optional<double> timeout, double fallback) {
    const double seconds = timeout.value_or(fallback);
    if (!(seconds >= 0.0 && seconds <= 30.0)) {
        throw Error(ErrorCode::InvalidArgument, "timeout must be 0..30 seconds");
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(seconds));
}

void run_check(const Check& check) {
    if (check) {
        check();
    }
}

// The only place that touches the Display type of display.hpp.
autogui::Rect display_bounds(const Display& display) { return display.bounds(); }
void display_validate(const Display& display) { display.validate(); }

// ---- tools ------------------------------------------------------------------

ToolResult windows_list(Session& session, const json& args, const Check& check) {
    auto [title, process, foreground, titled_only] =
        decode(args, "struct List", {"title", "process", "foreground", "titled_only"},
               [](const Args& a) {
                   return std::tuple{a.opt_string("title"), a.opt_string("process"),
                                     a.opt_bool("foreground"), a.opt_bool("titled_only")};
               });
    const desktop::WindowFilter filter = window_filter(
        std::move(title), std::move(process), foreground.value_or(false), titled_only.value_or(false));
    run_check(check);
    std::vector<autogui::Window> windows = desktop::list(session.window_settings(), filter);
    std::vector<json> results = session.register_windows(std::move(windows), check);
    return ToolResult{json{{"windows", std::move(results)}, {"coordinates", kCoordinates}}};
}

ToolResult window_wait(Session& session, const json& args, const Check& check) {
    auto [title, process, state_text, timeout_value] =
        decode(args, "struct WindowWait", {"title", "process", "state", "timeout"},
               [](const Args& a) {
                   return std::tuple{a.opt_string("title"), a.opt_string("process"),
                                     req_string(a, "state"), a.opt_f64("timeout")};
               });

    const desktop::WaitState state = desktop::parse_wait_state(state_text);
    const std::chrono::nanoseconds timeout = wait_timeout(timeout_value, 5.0);
    if ((!title || title->empty()) && (!process || process->empty())) {
        throw Error(ErrorCode::InvalidArgument, "window_wait needs title or process");
    }
    const desktop::WindowFilter filter =
        window_filter(std::move(title), std::move(process), false, false);
    const auto start = std::chrono::steady_clock::now();
    std::vector<autogui::Window> windows =
        desktop::wait(session.window_settings(), filter, state, timeout, check);
    std::vector<json> results = session.register_windows(std::move(windows), check);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    return ToolResult{json{{"state", state_text},
                           {"elapsed_ms", static_cast<std::uint64_t>(elapsed.count())},
                           {"windows", std::move(results)},
                           {"note", "targets refreshed; previous targets are invalid"}}};
}

ToolResult app_launch(Session& session, const json& args, const Check& check) {
    auto [path, launch_args, cwd, wait_title, timeout_value] =
        decode(args, "struct AppLaunch", {"path", "args", "cwd", "wait_title", "timeout"},
               [](const Args& a) {
                   const json* list = a.raw("args");
                   return std::tuple{req_string(a, "path"),
                                     list ? to_strings(*list) : std::vector<std::string>{},
                                     a.opt_string("cwd"), a.opt_string("wait_title"),
                                     a.opt_f64("timeout")};
               });

    const std::chrono::nanoseconds timeout = wait_timeout(timeout_value, 10.0);
    if (wait_title) {
        if (desktop::is_blank(*wait_title)) {
            throw Error(ErrorCode::InvalidArgument, "wait_title must not be empty");
        }
    }
    const desktop::Launch launch{std::move(path), std::move(launch_args), std::move(cwd)};
    run_check(check);
    const std::uint32_t pid = desktop::launch(launch, check);
    if (!wait_title) {
        return ToolResult{json{
            {"pid", pid},
            {"note", "process started; use window_wait or windows_list to find its window"}}};
    }
    const desktop::WindowFilter filter = window_filter(std::move(wait_title), std::nullopt, false, false);
    std::vector<autogui::Window> windows;
    try {
        windows = desktop::wait(session.window_settings(), filter, desktop::WaitState::Present,
                                timeout, check);
    } catch (const Error& e) {
        // Keep the Io kind so the caller still sees a timeout, with the pid.
        if (e.code() == ErrorCode::Io) {
            throw Error(ErrorCode::Io, "process " + std::to_string(pid) + " started, but " + e.what());
        }
        throw;
    }
    std::vector<json> results = session.register_windows(std::move(windows), check);
    return ToolResult{json{{"pid", pid},
                           {"windows", std::move(results)},
                           {"note", "targets refreshed; window may belong to a different process than pid"}}};
}

ToolResult window_control(Session& session, const json& args, const Check& check) {
    const auto [target, action, x, y, width, height] =
        decode(args, "struct Control", {"target", "action", "x", "y", "width", "height"},
               [](const Args& a) {
                   return std::tuple{req_string(a, "target"), req_string(a, "action"),
                                     a.opt_i32("x"), a.opt_i32("y"), a.opt_i32("width"),
                                     a.opt_i32("height")};
               });

    std::optional<std::pair<std::int32_t, std::int32_t>> pair;
    if (action == "move" && !width && !height) {
        if (!x) {
            throw Error(ErrorCode::InvalidArgument, "x required");
        }
        if (!y) {
            throw Error(ErrorCode::InvalidArgument, "y required");
        }
        pair = std::make_pair(*x, *y);
    } else if (action == "resize" && !x && !y) {
        if (!width) {
            throw Error(ErrorCode::InvalidArgument, "width required");
        }
        if (!height) {
            throw Error(ErrorCode::InvalidArgument, "height required");
        }
        pair = std::make_pair(*width, *height);
    } else if (!x && !y && !width && !height) {
        pair = std::nullopt;
    } else {
        throw Error(ErrorCode::InvalidArgument, "coordinates do not match action");
    }
    const autogui::Window window = session.target(target);
    run_check(check);
    desktop::apply_action(window, session.window_settings(), action, pair, check);
    if (action == "close") {
        return ToolResult{json{
            {"close_requested", true},
            {"note", "WM_CLOSE posted; app may request confirmation or remain open"}}};
    }
    return ToolResult{window_info(window)};
}

ToolResult window_to_display(Session& session, const json& args, const Check& check) {
    // Two fields listed as "one of", unlike Args' "`a` or `b`".
    for (const auto& [key, _] : args.items()) {
        if (args.is_object() && key != "target" && key != "display") {
            bad_arguments("unknown field `" + key + "`, expected one of `target`, `display`");
        }
    }
    const auto [target, display_key] =
        decode(args, "struct DisplayMove", {"target", "display"}, [](const Args& a) {
            return std::pair{req_string(a, "target"), req_string(a, "display")};
        });

    const Display display = session.display(display_key);
    const autogui::Window window = session.target(target);
    json previous = window_info(window);
    run_check(check);
    desktop::move_window_into(
        window, session.window_settings(), display_bounds(display),
        [&display] { display_validate(display); }, [&check] { run_check(check); });
    run_check(check);
    return ToolResult{json{{"target", target},
                           {"display", display_key},
                           {"previous", std::move(previous)},
                           {"current", window_info(window)}}};
}

} // namespace

ToolResult call_window(Session& session, const std::string& name, const json& args,
                       const Check& check) {
    if (name == "windows_list") {
        return windows_list(session, args, check);
    }
    if (name == "window_wait") {
        return window_wait(session, args, check);
    }
    if (name == "app_launch") {
        return app_launch(session, args, check);
    }
    if (name == "window_control") {
        return window_control(session, args, check);
    }
    if (name == "window_to_display") {
        return window_to_display(session, args, check);
    }
    throw Error(ErrorCode::InvalidArgument, "unknown tool");
}

} // namespace cppautogui::native::parity
