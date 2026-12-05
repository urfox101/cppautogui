#include "cua_tools.hpp"

#include "cua_tools_data.hpp"

#include <algorithm>
#include <array>

namespace cppautogui::native::parity {
namespace {

constexpr std::array<std::string_view, 5> input_tools{"key_down", "key_up", "mouse_down",
                                                      "mouse_up", "release_inputs"};
constexpr std::array<std::string_view, 2> clipboard_tools{"clipboard_read", "clipboard_write"};
constexpr std::array<std::string_view, 4> observe_tools{"zoom", "get_window_state", "list_apps",
                                                        "health_report"};
constexpr std::array<std::string_view, 3> recording_tools{"start_recording", "stop_recording",
                                                          "recording_status"};

constexpr std::array<std::string_view, 9> after_stop{
    "key_up",         "release_inputs",  "clipboard_read",   "zoom",
    "list_apps",      "health_report",   "stop_recording",   "recording_status",
    "start_recording",
};

// get_window_state takes a new capture, so it replaces the proof itself.
// mouse_down/mouse_up consume the proof like pointer_move (or drop it when
// they do not move).
constexpr std::array<std::string_view, 10> keeps_proof{
    "zoom",          "list_apps",       "health_report",    "clipboard_read",
    "recording_status", "start_recording", "stop_recording", "get_window_state",
    "mouse_down",    "mouse_up",
};

template <std::size_t N>
bool listed(const std::array<std::string_view, N>& names, std::string_view name) noexcept {
    return std::find(names.begin(), names.end(), name) != names.end();
}

} // namespace

const json& cua_definitions() {
    static const json catalog = [] {
        auto tools = json::array();
        for (const auto* text : {cua_input_definitions, cua_clipboard_definitions,
                                 cua_observe_definitions, cua_recording_definitions}) {
            for (auto& tool : json::parse(text)) tools.push_back(std::move(tool));
        }
        return tools;
    }();
    return catalog;
}

bool is_cua_tool(std::string_view name) noexcept {
    return listed(input_tools, name) || listed(clipboard_tools, name) ||
           listed(observe_tools, name) || listed(recording_tools, name);
}

bool cua_allowed_after_stop(std::string_view name, const json& arguments) noexcept {
    if (name == "mouse_up") {
        return !(arguments.is_object() &&
                 (arguments.contains("x") || arguments.contains("y") ||
                  arguments.contains("capture_id")));
    }
    return listed(after_stop, name);
}

bool cua_preserves_proof(std::string_view name) noexcept { return listed(keeps_proof, name); }

ToolResult call_cua(Session& session, const std::string& name, const json& args, const Check& check) {
    if (listed(input_tools, name)) return call_cua_input(session, name, args, check);
    if (listed(clipboard_tools, name)) return call_cua_clipboard(session, name, args, check);
    if (listed(observe_tools, name)) return call_cua_observe(session, name, args, check);
    if (listed(recording_tools, name)) return call_cua_recording(session, name, args, check);
    throw autogui::Error(autogui::ErrorCode::InvalidArgument, "unknown tool");
}

ToolResult cua_around_call(Session& session, const std::string& name, const json& arguments,
                           const std::function<ToolResult()>& dispatch,
                           std::optional<std::size_t> depth) {
    // Runs on success and on every error, including the stopped error the
    // latch raises for input tools after the chord.
    struct ReleaseWhenStopped {
        Session& session;
        ~ReleaseWhenStopped() {
            if (session.stopped()) {
                cua_release_held_inputs(session);
            }
        }
    } const release{session};
    return cua_record_call(session, name, arguments, dispatch, depth);
}

} // namespace cppautogui::native::parity
