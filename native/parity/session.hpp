#pragma once
// Per-connection state for the rsautogui-parity tools. This mirrors
// rsautogui crates/control/src/mcp/session.rs (commit 3e52013): one Session
// owns the window targets, display references and the single latest capture
// proof. It is owned by the MCP endpoint's session object, never global.

#include <autogui/error.hpp>
#include <autogui/gui.hpp>
#include <autogui/stop.hpp>
#include <autogui/types.hpp>
#include <autogui/window.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "display.hpp"

namespace cppautogui::native::parity {

namespace cua_input {
class HeldInputLedger;
} // namespace cua_input

using json = nlohmann::json;

// Called at cancellation points. Throws autogui::Error (Stopped, Cancelled).
using Check = std::function<void()>;

// structuredContent of a successful call, plus an optional PNG image block.
struct ToolResult {
    json data;
    std::optional<std::string> png_base64{};
    // True when the result must be sent with isError: true although it
    // carries data (a `run` batch ended by stopped, fail_safe or cancelled).
    bool is_error{false};
};

using StepDispatch = std::function<ToolResult(const std::string&, const json&, const Check&)>;

// Single-use proof of what the agent observed (rsautogui mcp/input.rs).
// A window capture binds `target` (and optionally `display`); a display
// capture binds only `display`, with bounds equal to the captured region.
struct CaptureProof {
    std::string id;
    std::optional<std::string> target{};
    std::optional<std::string> display{};
    autogui::Rect bounds{};
    autogui::Rect region{};
    autogui::Screenshot frame{}; // full-resolution pixels of `region`
    autogui::Size image{};       // size of the PNG the agent received
    std::chrono::steady_clock::time_point taken{};

    // Throws InvalidArgument when older than 60 seconds.
    void fresh(std::chrono::steady_clock::time_point now) const;
    // Exactly one of target/display must be supplied and match this proof
    // and `id`, and the proof must be fresh; InvalidArgument otherwise.
    void bind(const std::optional<std::string>& target, const std::optional<std::string>& display,
              std::string_view id, std::chrono::steady_clock::time_point now) const;
    // Maps an image-relative point to desktop pixels after bind().
    [[nodiscard]] autogui::Point point(const std::optional<std::string>& target,
                                       const std::optional<std::string>& display,
                                       std::string_view id, std::int32_t x, std::int32_t y,
                                       std::chrono::steady_clock::time_point now) const;
};

class Session {
  public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    // `gui` and `stop` are owned by the caller and outlive the Session.
    Session(autogui::AutoGui& gui, autogui::stop::StopLatch& stop, Clock clock = {});
    // Keeps the latch available to UIA jobs that can outlive the calling thread.
    Session(autogui::AutoGui& gui, std::shared_ptr<autogui::stop::StopLatch> stop, Clock clock = {});
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    [[nodiscard]] autogui::AutoGui& gui() noexcept { return gui_; }
    [[nodiscard]] autogui::WindowSettings window_settings() const {
        return autogui::WindowSettings::from(gui_.settings());
    }
    [[nodiscard]] const Check& worker_stop_guard() const noexcept { return worker_stop_guard_; }
    // All tools that bring a target forward share the desktop's activation path.
    void activate(const autogui::Window& window, const Check& check);
    [[nodiscard]] std::chrono::steady_clock::time_point now() const;
    // True once the stop chord was seen (read-only).
    [[nodiscard]] bool stopped() const noexcept { return stop_.tripped(); }

    // Window targets ("w<generation>-<index>"). target() validates that the
    // window still exists; throws InvalidArgument
    // "unknown/stale target; call windows_list again".
    [[nodiscard]] autogui::Window target(const std::string& key) const;
    // Replaces all targets with a new generation and returns one JSON detail
    // object per window, each including its "target" key.
    std::vector<json> register_windows(std::vector<autogui::Window> windows, const Check& check);

    // Display references ("d<generation>-<index>"); throws InvalidArgument
    // "unknown/stale display; call displays_list again".
    [[nodiscard]] Display display(const std::string& key) const;
    std::vector<json> register_displays(std::vector<Display> displays, const Check& check);

    // The next single-use capture id ("c1", "c2", ...).
    [[nodiscard]] std::string next_capture_id();

    // The latest unused capture proof. Tools that can change focus, pixels,
    // targets or display references reset it before running (see call()).
    std::optional<CaptureProof> capture{};


    // Nesting depth of call(); above zero while `run` executes its steps.
    [[nodiscard]] std::size_t depth() const noexcept { return depth_; }
    // Batch depth of the caller around this Session, set while a flattened
    // 0.3.2 `run` step enters Session::call; recordings add it to depth().
    [[nodiscard]] std::size_t outer_depth() const noexcept { return outer_depth_; }
    void set_outer_depth(std::size_t depth) noexcept { outer_depth_ = depth; }

    // True when this Session implements `name`.
    [[nodiscard]] static bool handles(std::string_view name) noexcept;
    // Tool definitions for every tool this Session implements, in the
    // rsautogui tools/list order, as a JSON array.
    [[nodiscard]] static const json& definitions();

    // Runs one tool: applies the stop latch and proof invalidation rules of
    // rsautogui Session::dispatch, then calls the owning module. Throws
    // autogui::Error or std::invalid_argument; never returns an error result.
    ToolResult call(const std::string& name, const json& arguments, const Check& check = {},
                    const StepDispatch& dispatch_step = {});

    // Keys and buttons held by key_down/mouse_down. Thread-safe; it lives
    // outside modules() so the stop watcher can release without the stdio
    // thread's state.
    [[nodiscard]] cua_input::HeldInputLedger& held_inputs() const noexcept { return *held_inputs_; }

    // Opaque per-module state (for example the UI Automation client).
    struct ModuleState;
    [[nodiscard]] ModuleState& modules() noexcept { return *modules_; }

  private:
    // call() without the extension hooks (cua_around_call).
    ToolResult dispatch(const std::string& name, const json& arguments, const Check& check,
                        const StepDispatch& dispatch_step);

    autogui::AutoGui& gui_;
    autogui::stop::StopLatch& stop_;
    Check worker_stop_guard_;
    Clock clock_;
    std::map<std::string, autogui::Window, std::less<>> targets_;
    std::uint64_t generation_{0};
    std::map<std::string, Display, std::less<>> displays_;
    std::uint64_t display_generation_{0};
    std::uint64_t capture_generation_{0};
    std::size_t depth_{0};
    std::size_t outer_depth_{0};
    std::unique_ptr<ModuleState> modules_;
    std::shared_ptr<cua_input::HeldInputLedger> held_inputs_;
};

// One entry point per module, mirroring rsautogui mcp/<module>.rs `call`.
// Each validates its own arguments (unknown fields are rejected) before any
// desktop side effect.
ToolResult call_capture(Session&, const std::string& name, const json& args, const Check&);
ToolResult call_pointer(Session&, const std::string& name, const json& args, const Check&);
ToolResult call_window(Session&, const std::string& name, const json& args, const Check&);
ToolResult call_locate(Session&, const std::string& name, const json& args, const Check&);
ToolResult call_paste(Session&, const std::string& name, const json& args, const Check&);
ToolResult call_ui(Session&, const std::string& name, const json& args, const Check&);

} // namespace cppautogui::native::parity
