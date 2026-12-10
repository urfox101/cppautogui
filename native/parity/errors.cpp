#include "errors.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace cppautogui::native::parity {
namespace {

using autogui::Error;
using autogui::ErrorCode;
using nlohmann::json;

constexpr std::string_view cancelled_hint =
    "request was cancelled or the client disconnected; no further input was sent";

bool starts_with(std::string_view text, std::string_view prefix) noexcept {
    return text.substr(0, prefix.size()) == prefix;
}
bool ends_with(std::string_view text, std::string_view suffix) noexcept {
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}
bool contains(std::string_view text, std::string_view part) noexcept {
    return text.find(part) != std::string_view::npos;
}
std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// Rust Display prefix of each payload-carrying variant.
std::string_view prefix_of(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::InvalidArgument:
        return "invalid argument: ";
    case ErrorCode::PermissionDenied:
        return "permission denied: ";
    case ErrorCode::Input:
        return "input backend: ";
    case ErrorCode::Screenshot:
        return "screenshot: ";
    case ErrorCode::Clipboard:
        return "clipboard: ";
    case ErrorCode::Uia:
        return "ui automation: ";
    case ErrorCode::FeatureDisabled:
        return "feature disabled: ";
    case ErrorCode::Io:
        return "io: ";
    default:
        return {};
    }
}

// The variant payload: what() without a Rust prefix the thrower may have added.
std::string inner(const Error& error) {
    std::string_view text = error.what();
    const auto prefix = prefix_of(error.code());
    if (!prefix.empty() && starts_with(text, prefix)) {
        text.remove_prefix(prefix.size());
    }
    return std::string(text);
}

// The SDK writes "fail-safe triggered at corner (x, y)"; Rust formats the
// point with Debug: "fail-safe triggered at corner Point { x: 0, y: 0 }".
std::string failsafe_message(std::string_view what) {
    int x = 0;
    int y = 0;
    const auto open = what.rfind('(');
    if (open != std::string_view::npos &&
        std::sscanf(std::string(what.substr(open)).c_str(), "(%d, %d)", &x, &y) == 2) {
        return "fail-safe triggered at corner Point { x: " + std::to_string(x) +
               ", y: " + std::to_string(y) + " }";
    }
    return std::string(what);
}

bool default_retryable(std::string_view code) noexcept {
    return code == "image_not_found" || code == "fail_safe" || code == "timeout" ||
           code == "cancelled" || code == "input_failed" || code == "capture_failed";
}

ToolError make(std::string code, std::string message, std::string hint = {}) {
    const bool retry = default_retryable(code);
    return ToolError{std::move(code), std::move(message), std::move(hint), retry};
}

// protocol ToolError::from_io, classified by message (no io::ErrorKind in C++).
ToolError from_io(const std::string& message, const std::string& payload) {
    const auto text = lower(payload);
    if (contains(text, "not found") || contains(text, "cannot find") ||
        contains(text, "no such file")) {
        return make("not_found", message);
    }
    if (contains(text, "access is denied") || contains(text, "permission denied")) {
        return make("permission_denied", message);
    }
    return make("internal", message);
}

ToolError report_error(const Error& error) {
    const auto payload = inner(error);
    const auto message = error_message(error);
    switch (error.code()) {
    case ErrorCode::Cancelled:
        return make("cancelled", std::string(error.what()), std::string(cancelled_hint));
    case ErrorCode::WindowNotFound:
        return make("window_not_found", message,
                    "the window closed or changed identity; re-run windows_list (or "
                    "window_wait) for fresh targets");
    case ErrorCode::PermissionDenied: {
        if (contains(payload, "SetForegroundWindow")) {
            auto e = make("permission_denied", message,
                          "Windows foreground lock or an elevated (administrator) window "
                          "refused focus; retry window_control activate, or use display_capture "
                          "then click_at with display to click the window directly");
            e.retryable = true;
            return e;
        }
        if (contains(payload, "foreground")) {
            auto e = make("permission_denied", message,
                          "another window took focus; re-run capture (which activates the "
                          "target) before sending input");
            e.retryable = true;
            return e;
        }
        if (contains(payload, "AUTOGUI_ALLOW_LAUNCH")) {
            return make("permission_denied", message,
                        "the user must start the MCP server with AUTOGUI_ALLOW_LAUNCH=1 to allow "
                        "app_launch");
        }
        return make("permission_denied", message,
                    "the target may be elevated or on a secure desktop; run the agent at the "
                    "same integrity level");
    }
    case ErrorCode::FailSafe:
        return make("fail_safe", message,
                    "the cursor is on a primary-monitor corner (fail-safe); move it off the "
                    "corner, then retry");
    case ErrorCode::ImageNotFound:
        return make("image_not_found", message,
                    "call capture to confirm the template is visible; check scale (DPI/zoom) "
                    "and confidence, or use a more distinctive template");
    case ErrorCode::UnsupportedPlatform:
        return make("unsupported", message, "this tool works only on Windows");
    case ErrorCode::FeatureDisabled:
        return make("unsupported", message,
                    "install an cppautogui-control build with this feature enabled");
    case ErrorCode::Input:
        return make("input_failed", message,
                    "the input backend failed; run session_status to check for a locked, "
                    "disconnected or secure desktop");
    case ErrorCode::Screenshot:
        return make("capture_failed", message,
                    "screen capture failed; run session_status to check for a locked, "
                    "disconnected or display-less session");
    case ErrorCode::ElementNotFound:
        return make("element_not_found", message,
                    "no UI element matched; run ui_snapshot again for fresh element refs, or "
                    "use name_match contains, a role or automation_id");
    case ErrorCode::AmbiguousElement:
        return make("ambiguous_element", message,
                    "several UI elements matched; add role or automation_id, or pass an "
                    "element ref from ui_snapshot");
    case ErrorCode::Stopped:
        return make("stopped", message,
                    "the user pressed Ctrl+Alt+F12 to stop; tell the user, and do not resume "
                    "input until they restart the MCP server");
    case ErrorCode::Clipboard:
        return make("input_failed", message,
                    "another program holds the clipboard; retry, or use type_text");
    case ErrorCode::Uia: {
        if (starts_with(payload, "unconfirmed:")) {
            return make("internal", message,
                        "the action may already have taken effect; re-observe with ui_snapshot "
                        "(or capture) before retrying");
        }
        return make("internal", message,
                    "UI Automation failed or the app is not responding; retry once, then fall "
                    "back to capture and pixel tools");
    }
    case ErrorCode::InvalidArgument: {
        // "...; retry" marks a transient race (window moved, focus changed).
        auto e = make("invalid_argument", message);
        e.retryable = ends_with(payload, "retry") || contains(payload, "; retry ");
        return e;
    }
    case ErrorCode::Io:
        if (contains(lower(payload), "timed out")) {
            return make("timeout", message,
                        "the wait did not reach its state in time; raise timeout, or re-observe "
                        "(windows_list, capture, ui_snapshot) to check the current state");
        }
        return from_io(message, payload);
    }
    return make("internal", message, "unexpected failure; re-observe before retrying");
}

[[noreturn]] void type_error(const json& value, std::string_view expected) {
    std::string unexpected;
    switch (value.type()) {
    case json::value_t::null:
        unexpected = "null";
        break;
    case json::value_t::boolean:
        unexpected = std::string("boolean `") + (value.get<bool>() ? "true" : "false") + "`";
        break;
    case json::value_t::number_integer:
    case json::value_t::number_unsigned:
        unexpected = "integer `" + value.dump() + "`";
        break;
    case json::value_t::number_float:
        unexpected = "floating point `" + value.dump() + "`";
        break;
    case json::value_t::string:
        unexpected = "string " + value.dump();
        break;
    case json::value_t::array:
        unexpected = "sequence";
        break;
    case json::value_t::object:
        unexpected = "map";
        break;
    default:
        unexpected = "value";
        break;
    }
    invalid_arguments("invalid type: " + unexpected + ", expected " + std::string(expected));
}

[[noreturn]] void value_error(const json& value, std::string_view expected) {
    invalid_arguments("invalid value: integer `" + value.dump() + "`, expected " +
                      std::string(expected));
}

template <class T>
T integer(const json& value, std::string_view expected) {
    if (value.is_number_unsigned()) {
        const auto v = value.get<std::uint64_t>();
        if (v > static_cast<std::uint64_t>(std::numeric_limits<T>::max())) {
            value_error(value, expected);
        }
        return static_cast<T>(v);
    }
    if (value.is_number_integer()) {
        const auto v = value.get<std::int64_t>();
        if constexpr (std::numeric_limits<T>::is_signed) {
            if (v < static_cast<std::int64_t>(std::numeric_limits<T>::min()) ||
                v > static_cast<std::int64_t>(std::numeric_limits<T>::max())) {
                value_error(value, expected);
            }
        } else {
            if (v < 0) {
                value_error(value, expected);
            }
        }
        return static_cast<T>(v);
    }
    type_error(value, expected);
}

template <class Names>
[[noreturn]] void unknown_field(const std::string& key, const Names& fields) {
    std::string expected;
    const auto count = fields.size();
    if (count == 0) {
        expected = "there are no fields";
    } else if (count == 1) {
        expected = "expected `" + std::string(*fields.begin()) + "`";
    } else if (count == 2) {
        expected = "expected `" + std::string(*fields.begin()) + "` or `" +
                   std::string(*(fields.begin() + 1)) + "`";
    } else {
        expected = "expected one of ";
        bool first = true;
        for (const auto field : fields) {
            expected += (first ? "`" : ", `") + std::string(field) + "`";
            first = false;
        }
    }
    invalid_arguments("unknown field `" + key + "`, " + expected);
}

} // namespace

std::string ToolError::text() const {
    return hint.empty() ? message : message + ". Hint: " + hint;
}

json ToolError::structured() const {
    return {
        {"code", code},
        {"message", message},
        {"hint", hint.empty() ? json(nullptr) : json(hint)},
        {"retryable", retryable},
    };
}

json ToolError::to_result() const {
    return {
        {"content", json::array({{{"type", "text"}, {"text", text()}}})},
        {"structuredContent", structured()},
        {"isError", true},
    };
}

std::string error_message(const Error& error) {
    switch (error.code()) {
    case ErrorCode::FailSafe:
        return failsafe_message(error.what());
    case ErrorCode::ImageNotFound:
        return "image not found";
    case ErrorCode::UnsupportedPlatform:
        return "unsupported platform";
    case ErrorCode::WindowNotFound:
        return "window not found";
    case ErrorCode::ElementNotFound:
        return "ui element not found";
    case ErrorCode::Stopped:
        return "stopped by the emergency stop chord (Ctrl+Alt+F12)";
    case ErrorCode::AmbiguousElement:
    case ErrorCode::Cancelled:
        return error.what();
    default:
        return std::string(prefix_of(error.code())) + inner(error);
    }
}

ToolError report(const std::exception_ptr& error) {
    try {
        std::rethrow_exception(error);
    } catch (const Error& e) {
        return report_error(e);
    } catch (const std::invalid_argument& e) {
        std::string message = e.what();
        if (!starts_with(message, "invalid tool arguments: ")) {
            message = "invalid tool arguments: " + message;
        }
        return make("invalid_argument", std::move(message),
                    "check the tool's inputSchema in tools/list; unknown fields are rejected");
    } catch (const std::exception& e) {
        return make("internal", e.what(), "unexpected failure; re-observe before retrying");
    } catch (...) {
        return make("internal", "unknown exception",
                    "unexpected failure; re-observe before retrying");
    }
}

std::string describe(const std::exception_ptr& error) { return report(error).text(); }

json error_result(const std::exception_ptr& error) { return report(error).to_result(); }

void invalid_arguments(std::string_view detail) {
    throw std::invalid_argument("invalid tool arguments: " + std::string(detail));
}

Error cancelled() {
    return Error(ErrorCode::Cancelled, "request cancelled or client disconnected");
}

Args::Args(const json& value, std::initializer_list<std::string_view> fields,
           std::string_view type_name)
    : value_(value) {
    if (!value.is_object()) {
        type_error(value, type_name);
    }
    for (const auto& [key, _] : value.items()) {
        if (std::find(fields.begin(), fields.end(), key) == fields.end()) {
            unknown_field(key, fields);
        }
    }
}

void decode_fields(const json& value, std::string_view type, std::span<const FieldSpec> fields) {
    std::vector<std::string_view> names;
    for (const FieldSpec& field : fields) {
        names.push_back(field.name);
    }
    if (!value.is_object()) {
        type_error(value, type);
    }
    for (const auto& [key, item] : value.items()) {
        const auto field = std::find_if(fields.begin(), fields.end(),
                                        [&](const FieldSpec& f) { return f.name == key; });
        if (field == fields.end()) {
            unknown_field(key, names);
        }
        if (item.is_null() && !field->required) {
            continue; // Option<T>: null is None
        }
        switch (field->kind) {
        case FieldKind::String:
            (void)to_string(item);
            break;
        case FieldKind::Usize:
            (void)integer<std::uint64_t>(item, "usize");
            break;
        case FieldKind::U32:
            (void)to_u32(item);
            break;
        case FieldKind::F64:
            if (!item.is_number()) {
                type_error(item, "f64");
            }
            break;
        case FieldKind::Strings:
            (void)to_strings(item);
            break;
        }
    }
    for (const FieldSpec& field : fields) {
        if (field.required && !value.contains(field.name)) {
            invalid_arguments("missing field `" + std::string(field.name) + "`");
        }
    }
}

const json* Args::raw(std::string_view key) const {
    const auto it = value_.find(key);
    if (it == value_.end() || it->is_null()) {
        return nullptr;
    }
    return &*it;
}

const json& Args::required(std::string_view key) const {
    const auto it = value_.find(key);
    if (it == value_.end()) {
        invalid_arguments("missing field `" + std::string(key) + "`");
    }
    return *it;
}

std::int32_t Args::i32(std::string_view key) const { return to_i32(required(key)); }
std::optional<std::int32_t> Args::opt_i32(std::string_view key) const {
    const auto* v = raw(key);
    return v ? std::optional(to_i32(*v)) : std::nullopt;
}
std::optional<std::uint32_t> Args::opt_u32(std::string_view key) const {
    const auto* v = raw(key);
    return v ? std::optional(to_u32(*v)) : std::nullopt;
}
std::optional<std::uint64_t> Args::opt_u64(std::string_view key) const {
    const auto* v = raw(key);
    return v ? std::optional(to_u64(*v)) : std::nullopt;
}
std::optional<bool> Args::opt_bool(std::string_view key) const {
    const auto* v = raw(key);
    return v ? std::optional(to_bool(*v)) : std::nullopt;
}
std::optional<double> Args::opt_f64(std::string_view key) const {
    const auto* v = raw(key);
    if (v && !v->is_number()) {
        type_error(*v, "f64");
    }
    return v ? std::optional(v->get<double>()) : std::nullopt;
}
std::string Args::string(std::string_view key) const { return to_string(required(key)); }
std::optional<std::string> Args::opt_string(std::string_view key) const {
    const auto* v = raw(key);
    return v ? std::optional(to_string(*v)) : std::nullopt;
}

std::int32_t to_i32(const json& value) { return integer<std::int32_t>(value, "i32"); }
std::uint32_t to_u32(const json& value) { return integer<std::uint32_t>(value, "u32"); }
std::uint64_t to_u64(const json& value) { return integer<std::uint64_t>(value, "u64"); }
bool to_bool(const json& value) {
    if (!value.is_boolean()) {
        type_error(value, "a boolean");
    }
    return value.get<bool>();
}
std::string to_string(const json& value) {
    if (!value.is_string()) {
        type_error(value, "a string");
    }
    return value.get<std::string>();
}
const json& to_sequence(const json& value) {
    if (!value.is_array()) {
        type_error(value, "a sequence");
    }
    return value;
}
std::vector<std::string> to_strings(const json& value) {
    std::vector<std::string> out;
    for (const json& item : to_sequence(value)) {
        out.push_back(to_string(item));
    }
    return out;
}

} // namespace cppautogui::native::parity
