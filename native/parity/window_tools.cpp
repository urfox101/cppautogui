// Window tools: windows_list, window_wait, app_launch, window_control and
// window_to_display. Port of rsautogui crates/control/src/mcp/window.rs
// (commit 3e52013).

#include "desktop.hpp"
#include "session.hpp"
#include "window_info.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>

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

std::string unexpected(const json& v) {
    switch (v.type()) {
    case json::value_t::null:
        return "null";
    case json::value_t::boolean:
        return std::string("boolean `") + (v.get<bool>() ? "true" : "false") + "`";
    case json::value_t::number_integer:
    case json::value_t::number_unsigned:
        return "integer `" + v.dump() + "`";
    case json::value_t::number_float:
        return "floating point `" + v.dump() + "`";
    case json::value_t::string:
        return "string " + v.dump();
    case json::value_t::array:
        return "sequence";
    default:
        return "map";
    }
}

// Rejects non-objects and unknown fields; `expected` lists every field.
void check_object(const json& args, const char* name,
                  std::initializer_list<const char*> expected) {
    if (!args.is_object()) {
        bad_arguments("invalid type: " + unexpected(args) + ", expected struct " + name);
    }
    for (const auto& item : args.items()) {
        const bool known = std::any_of(expected.begin(), expected.end(), [&](const char* f) {
            return item.key() == f;
        });
        if (!known) {
            std::string list;
            for (const char* f : expected) {
                list += (list.empty() ? "`" : ", `") + std::string(f) + "`";
            }
            bad_arguments("unknown field `" + item.key() + "`, expected " +
                          (expected.size() == 1 ? "" : "one of ") + list);
        }
    }
}

// The member when present and not null.
const json* field(const json& args, const char* key) {
    const auto it = args.find(key);
    return it == args.end() || it->is_null() ? nullptr : &*it;
}

std::optional<std::string> opt_string(const json& args, const char* key) {
    const json* v = field(args, key);
    if (v == nullptr) {
        return std::nullopt;
    }
    if (!v->is_string()) {
        bad_arguments("invalid type: " + unexpected(*v) + ", expected a string");
    }
    return v->get<std::string>();
}

std::string req_string(const json& args, const char* key) {
    auto v = opt_string(args, key);
    if (!v) {
        bad_arguments(std::string("missing field `") + key + "`");
    }
    return *v;
}

std::optional<bool> opt_bool(const json& args, const char* key) {
    const json* v = field(args, key);
    if (v == nullptr) {
        return std::nullopt;
    }
    if (!v->is_boolean()) {
        bad_arguments("invalid type: " + unexpected(*v) + ", expected a boolean");
    }
    return v->get<bool>();
}

std::optional<double> opt_f64(const json& args, const char* key) {
    const json* v = field(args, key);
    if (v == nullptr) {
        return std::nullopt;
    }
    if (!v->is_number()) {
        bad_arguments("invalid type: " + unexpected(*v) + ", expected f64");
    }
    return v->get<double>();
}

std::optional<std::int32_t> opt_i32(const json& args, const char* key) {
    const json* v = field(args, key);
    if (v == nullptr) {
        return std::nullopt;
    }
    if (v->is_number_float() || !v->is_number()) {
        bad_arguments("invalid type: " + unexpected(*v) + ", expected i32");
    }
    if (v->is_number_unsigned()) {
        const auto u = v->get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
            bad_arguments("invalid value: integer `" + v->dump() + "`, expected i32");
        }
        return static_cast<std::int32_t>(u);
    }
    const auto i = v->get<std::int64_t>();
    if (i < std::numeric_limits<std::int32_t>::min() ||
        i > std::numeric_limits<std::int32_t>::max()) {
        bad_arguments("invalid value: integer `" + v->dump() + "`, expected i32");
    }
    return static_cast<std::int32_t>(i);
}

std::optional<std::vector<std::string>> opt_string_list(const json& args, const char* key) {
    const json* v = field(args, key);
    if (v == nullptr) {
        return std::nullopt;
    }
    if (!v->is_array()) {
        bad_arguments("invalid type: " + unexpected(*v) + ", expected a sequence");
    }
    std::vector<std::string> out;
    for (const json& item : *v) {
        if (!item.is_string()) {
            bad_arguments("invalid type: " + unexpected(item) + ", expected a string");
        }
        out.push_back(item.get<std::string>());
    }
    return out;
}

// ---- shared helpers ---------------------------------------------------------

std::size_t code_points(const std::string& text) {
    return static_cast<std::size_t>(std::count_if(text.begin(), text.end(), [](char c) {
        return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U;
    }));
}

desktop::WindowFilter window_filter(std::optional<std::string> title,
                                    std::optional<std::string> process, bool foreground,
                                    bool titled_only) {
    if ((title && code_points(*title) > 256) || (process && code_points(*process) > 260)) {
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

autogui::WindowSettings window_settings(Session& session) {
    return autogui::WindowSettings::from(session.gui().settings());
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
    check_object(args, "List", {"title", "process", "foreground", "titled_only"});
    auto title = opt_string(args, "title");
    auto process = opt_string(args, "process");
    const auto foreground = opt_bool(args, "foreground");
    const auto titled_only = opt_bool(args, "titled_only");
    const desktop::WindowFilter filter = window_filter(
        std::move(title), std::move(process), foreground.value_or(false), titled_only.value_or(false));
    run_check(check);
    std::vector<autogui::Window> windows = desktop::list(window_settings(session), filter);
    std::vector<json> results = session.register_windows(std::move(windows), check);
    return ToolResult{json{{"windows", std::move(results)}, {"coordinates", kCoordinates}}};
}

ToolResult window_wait(Session& session, const json& args, const Check& check) {
    check_object(args, "WindowWait", {"title", "process", "state", "timeout"});
    auto title = opt_string(args, "title");
    auto process = opt_string(args, "process");
    const std::string state_text = req_string(args, "state");
    const auto timeout_value = opt_f64(args, "timeout");

    const desktop::WaitState state = desktop::parse_wait_state(state_text);
    const std::chrono::nanoseconds timeout = wait_timeout(timeout_value, 5.0);
    if ((!title || title->empty()) && (!process || process->empty())) {
        throw Error(ErrorCode::InvalidArgument, "window_wait needs title or process");
    }
    const desktop::WindowFilter filter =
        window_filter(std::move(title), std::move(process), false, false);
    const auto start = std::chrono::steady_clock::now();
    std::vector<autogui::Window> windows =
        desktop::wait(window_settings(session), filter, state, timeout, check);
    std::vector<json> results = session.register_windows(std::move(windows), check);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    return ToolResult{json{{"state", state_text},
                           {"elapsed_ms", static_cast<std::uint64_t>(elapsed.count())},
                           {"windows", std::move(results)},
                           {"note", "targets refreshed; previous targets are invalid"}}};
}

ToolResult app_launch(Session& session, const json& args, const Check& check) {
    check_object(args, "AppLaunch", {"path", "args", "cwd", "wait_title", "timeout"});
    std::string path = req_string(args, "path");
    auto launch_args = opt_string_list(args, "args");
    auto cwd = opt_string(args, "cwd");
    auto wait_title = opt_string(args, "wait_title");
    const auto timeout_value = opt_f64(args, "timeout");

    const std::chrono::nanoseconds timeout = wait_timeout(timeout_value, 10.0);
    if (wait_title) {
        if (desktop::is_blank(*wait_title)) {
            throw Error(ErrorCode::InvalidArgument, "wait_title must not be empty");
        }
    }
    const desktop::Launch launch{std::move(path), launch_args.value_or(std::vector<std::string>{}),
                                 std::move(cwd)};
    run_check(check);
    const std::uint32_t pid = desktop::launch(launch);
    if (!wait_title) {
        return ToolResult{json{
            {"pid", pid},
            {"note", "process started; use window_wait or windows_list to find its window"}}};
    }
    const desktop::WindowFilter filter = window_filter(std::move(wait_title), std::nullopt, false, false);
    std::vector<autogui::Window> windows;
    try {
        windows = desktop::wait(window_settings(session), filter, desktop::WaitState::Present,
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
    check_object(args, "Control", {"target", "action", "x", "y", "width", "height"});
    const std::string target = req_string(args, "target");
    const std::string action = req_string(args, "action");
    const auto x = opt_i32(args, "x");
    const auto y = opt_i32(args, "y");
    const auto width = opt_i32(args, "width");
    const auto height = opt_i32(args, "height");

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
    desktop::apply_action(window, window_settings(session), action, pair);
    if (action == "close") {
        return ToolResult{json{
            {"close_requested", true},
            {"note", "WM_CLOSE posted; app may request confirmation or remain open"}}};
    }
    return ToolResult{window_info(window)};
}

ToolResult window_to_display(Session& session, const json& args, const Check& check) {
    check_object(args, "DisplayMove", {"target", "display"});
    const std::string target = req_string(args, "target");
    const std::string display_key = req_string(args, "display");

    const Display display = session.display(display_key);
    const autogui::Window window = session.target(target);
    json previous = window_info(window);
    run_check(check);
    desktop::move_window_into(
        window, window_settings(session), display_bounds(display),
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
