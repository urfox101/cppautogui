// Port of rsautogui crates/control/src/mcp/session.rs (commit 3e52013) and
// the CaptureProof binding of mcp/input.rs.
#include "session.hpp"

#include "batch_tools.hpp"
#include "capture_tools.hpp"
#include "change_tools.hpp"
#include "cua_input.hpp"
#include "cua_tools.hpp"
#include "desktop.hpp"
#include "errors.hpp"
#include "keyboard_tools.hpp"
#include "module_state.hpp"
#include "pointer_tools.hpp"
#include "screensaver_tools.hpp"
#include "status_tools.hpp"
#include "stop_guard.hpp"
#include "tools_data.hpp"
#include "ui_state.hpp"
#include "window_info.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <string>
#include <utility>

namespace cppautogui::native::parity {
namespace {

using autogui::Error;
using autogui::ErrorCode;

// Tools that never send input or change windows; they keep working after
// the emergency stop so the agent can still observe and report.
constexpr std::array<std::string_view, 9> read_only_after_stop{
    "session_status", "displays_list", "display_capture", "windows_list", "cursor_position",
    "window_wait",    "ui_snapshot",   "ui_wait",         "wait_change",
};

// Readiness queries and the pointer tools themselves keep the proof; every
// other call can change focus, pixels, targets or display references.
constexpr std::array<std::string_view, 8> preserves_proof{
    "click_at", "scroll", "pointer_move", "drag", "drag_path", "cursor_position",
    "session_status", "run",
};

template <std::size_t N>
bool listed(const std::array<std::string_view, N>& names, std::string_view name) noexcept {
    return std::find(names.begin(), names.end(), name) != names.end();
}

std::uint64_t next_generation(std::uint64_t current) {
    if (current == std::numeric_limits<std::uint64_t>::max()) {
        throw Error(ErrorCode::InvalidArgument, "restart session");
    }
    return current + 1;
}

std::string base_name(const std::string& path) {
    const auto slash = path.find_last_of("\\/");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// Counts one level of call() nesting; restores it on return and on unwind.
class DepthGuard {
  public:
    explicit DepthGuard(std::size_t& depth) noexcept : depth_(depth) { ++depth_; }
    ~DepthGuard() noexcept { --depth_; }
    DepthGuard(const DepthGuard&) = delete;
    DepthGuard& operator=(const DepthGuard&) = delete;

  private:
    std::size_t& depth_;
};

ToolResult displays_list(Session& session, const json& args, const Check& check) {
    const Args a(args, {}, "struct Empty");
    auto results = session.register_displays(Display::all(), check);
    return ToolResult{json{
        {"displays", std::move(results)},
        {"note", "Physical and IDD virtual monitors share the Windows input desktop. "
                 "Re-enumerate after changing display topology."},
    }};
}

} // namespace

UiState& ui_state(Session& session) { return session.modules().get<UiState>("ui"); }

ScreensaverState& screensaver_state(Session& session) {
    return session.modules().get<ScreensaverState>("screensaver");
}

void CaptureProof::fresh(std::chrono::steady_clock::time_point now) const {
    if (now - taken >= std::chrono::seconds{60}) {
        throw Error(ErrorCode::InvalidArgument, "capture expired; capture again");
    }
}

autogui::Point CaptureProof::point(const std::optional<std::string>& want_target,
                                   const std::optional<std::string>& want_display,
                                   std::string_view want_id, std::int32_t x, std::int32_t y,
                                   std::chrono::steady_clock::time_point now) const {
    if (want_target.has_value() == want_display.has_value()) {
        throw Error(ErrorCode::InvalidArgument,
                    "supply exactly one of target (window capture) or display (display_capture)");
    }
    bool bound = false;
    if (target && want_target) {
        bound = *target == *want_target;
    } else if (!target && want_display) {
        bound = display == want_display;
    }
    if (!bound || id != want_id) {
        throw Error(ErrorCode::InvalidArgument,
                    "capture does not match target/display/id; capture again");
    }
    fresh(now);
    if (!contains(autogui::Rect{0, 0, image.width, image.height}, x, y)) {
        throw Error(ErrorCode::InvalidArgument, "point must be inside the captured image");
    }
    const auto px = static_cast<std::int64_t>(region.left) + scale_axis(x, image.width, region.width);
    const auto py = static_cast<std::int64_t>(region.top) + scale_axis(y, image.height, region.height);
    constexpr auto lo = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min());
    constexpr auto hi = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max());
    if (px < lo || px > hi || py < lo || py > hi || !contains(bounds, px, py)) {
        throw Error(ErrorCode::InvalidArgument,
                    "point outside captured window or coordinate overflow");
    }
    return autogui::Point{static_cast<std::int32_t>(px), static_cast<std::int32_t>(py)};
}

Session::Session(autogui::AutoGui& gui, autogui::stop::StopLatch& stop, Clock clock)
    : gui_(gui), stop_(stop), clock_(std::move(clock)), modules_(std::make_unique<ModuleState>()),
      held_inputs_(std::make_shared<cua_input::HeldInputLedger>()) {}

Session::Session(autogui::AutoGui& gui, std::shared_ptr<autogui::stop::StopLatch> stop, Clock clock)
    : Session(gui, *stop, std::move(clock)) {
    worker_stop_guard_ = [stop = std::move(stop)] { check_stop(*stop); };
}

Session::~Session() { cua_release_held_inputs(*this); }

void Session::activate(const autogui::Window& window, const Check& check) {
    desktop::apply_action(window, window_settings(), "activate", std::nullopt, check);
}

std::chrono::steady_clock::time_point Session::now() const {
    return clock_ ? clock_() : std::chrono::steady_clock::now();
}

autogui::Window Session::target(const std::string& key) const {
    const auto it = targets_.find(key);
    if (it == targets_.end()) {
        throw Error(ErrorCode::InvalidArgument, "unknown/stale target; call windows_list again");
    }
    // Validates the captured HWND plus its originating process/thread identity.
    (void)it->second.title();
    return it->second;
}

std::vector<json> Session::register_windows(std::vector<autogui::Window> windows,
                                            const Check& check) {
    if (windows.size() > 512) {
        throw Error(ErrorCode::InvalidArgument, "over 512 windows; filter by title");
    }
    generation_ = next_generation(generation_);
    targets_.clear();
    std::vector<json> results;
    for (std::size_t index = 0; index < windows.size(); ++index) {
        if (check) {
            check();
        }
        auto& window = windows[index];
        json detail;
        try {
            detail = window_info(window);
        } catch (const Error& e) {
            if (e.code() == ErrorCode::WindowNotFound) {
                continue;
            }
            throw;
        }
        const auto process = process_info(window.hwnd());
        detail["pid"] = process ? json(process->first) : json(nullptr);
        detail["process"] = process ? json(base_name(process->second)) : json(nullptr);
        const auto cls = class_name(window.hwnd());
        detail["class"] = cls ? json(*cls) : json(nullptr);
        auto key = "w" + std::to_string(generation_) + "-" + std::to_string(index);
        detail["target"] = key;
        targets_.insert_or_assign(std::move(key), std::move(window));
        results.push_back(std::move(detail));
    }
    return results;
}

Display Session::display(const std::string& key) const {
    const auto it = displays_.find(key);
    if (it == displays_.end()) {
        throw Error(ErrorCode::InvalidArgument, "unknown/stale display; call displays_list again");
    }
    it->second.validate();
    return it->second;
}

std::vector<json> Session::register_displays(std::vector<Display> displays, const Check& check) {
    display_generation_ = next_generation(display_generation_);
    displays_.clear();
    std::vector<json> results;
    for (std::size_t index = 0; index < displays.size(); ++index) {
        if (check) {
            check();
        }
        auto key = "d" + std::to_string(display_generation_) + "-" + std::to_string(index);
        auto detail = display_info(displays[index]);
        detail["display"] = key;
        displays_.insert_or_assign(std::move(key), std::move(displays[index]));
        results.push_back(std::move(detail));
    }
    return results;
}

std::string Session::next_capture_id() {
    capture_generation_ = next_generation(capture_generation_);
    return "c" + std::to_string(capture_generation_);
}

bool Session::handles(std::string_view name) noexcept {
    return listed(rsautogui_tool_names, name) || is_cua_tool(name);
}

const json& Session::definitions() {
    static const json catalog = json::parse(parity_tool_definitions);
    return catalog;
}

ToolResult Session::call(const std::string& name, const json& arguments, const Check& check,
                         const StepDispatch& dispatch_step) {
    return cua_around_call(*this, name, arguments,
                           [&] { return dispatch(name, arguments, check, dispatch_step); });
}

ToolResult Session::dispatch(const std::string& name, const json& arguments, const Check& check,
                             const StepDispatch& dispatch_step) {
    const DepthGuard depth(depth_);
    // Once the stop chord was seen, input stays refused until restart.
    stop_.arm();
    // `screensaver status` only reads and `resume` restores the user's
    // settings; pause and stop change the desktop, so they stay refused.
    bool read_only = listed(read_only_after_stop, name) ||
                     (is_cua_tool(name) && cua_allowed_after_stop(name, arguments));
    if (!read_only && name == "screensaver" && arguments.is_object()) {
        const auto action = arguments.find("action");
        read_only = action != arguments.end() && action->is_string() &&
                    (*action == "status" || *action == "resume");
    }
    if (!read_only) {
        check_stop(stop_);
    }
    const Check outer = check ? check : Check([] {});
    const Check guarded = read_only ? outer : Check([this, outer] {
        check_stop(stop_);
        outer();
    });
    // Readiness queries preserve the proof; calls that can change focus,
    // pixels, targets or display references invalidate it even on failure.
    if (!listed(preserves_proof, name) && !cua_preserves_proof(name)) {
        capture.reset();
    }
    if (name == "displays_list") {
        return displays_list(*this, arguments, guarded);
    }
    if (name == "capture" || name == "display_capture") {
        return call_capture(*this, name, arguments, guarded);
    }
    if (name == "windows_list" || name == "window_wait" || name == "app_launch" ||
        name == "window_control" || name == "window_to_display") {
        return call_window(*this, name, arguments, guarded);
    }
    if (name == "click_at" || name == "scroll" || name == "pointer_move" || name == "drag" ||
        name == "drag_path") {
        return call_pointer(*this, name, arguments, guarded);
    }
    if (name == "locate" || name == "click_image") {
        return call_locate(*this, name, arguments, guarded);
    }
    if (name == "ui_snapshot" || name == "ui_click" || name == "ui_set_value" || name == "ui_wait") {
        return call_ui(*this, name, arguments, guarded);
    }
    if (name == "paste_text") {
        return call_paste(*this, name, arguments, guarded);
    }
    if (name == "session_status" || name == "cursor_position") {
        return call_status(*this, name, arguments, guarded);
    }
    if (name == "type_text" || name == "hotkey") {
        return call_keyboard(*this, name, arguments, guarded);
    }
    if (name == "screensaver") {
        return call_screensaver(*this, name, arguments, guarded);
    }
    if (name == "wait_change") {
        return call_change(*this, name, arguments, guarded);
    }
    if (is_cua_tool(name)) {
        return call_cua(*this, name, arguments, guarded);
    }
    if (name == "run") {
        auto result = call_batch(*this, name, arguments, guarded,
                                 [this, &guarded, &dispatch_step](const std::string& tool,
                                                                 const json& args) {
                                     return dispatch_step ? dispatch_step(tool, args, guarded)
                                                          : call(tool, args, guarded);
                                 });
        result.is_error = run_is_error(result);
        return result;
    }
    throw Error(ErrorCode::InvalidArgument, "unknown tool");
}

} // namespace cppautogui::native::parity
