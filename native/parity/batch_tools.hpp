#pragma once
// `run`: batched step execution. Port of rsautogui
// crates/control/src/mcp/batch.rs (commit 3e52013).
//
// Every step re-enters the session dispatcher through `dispatch_step` (the
// lead passes Session::call with its depth tracking and per-step action
// log), so capture proofs, the corner fail-safe, the stop latch and
// cancellation behave exactly as for single calls. The batch stops at the
// first failed step; a failed step is reported in the result, not as a tool
// error, unless it failed with stopped, fail_safe or cancelled.

#include "change_tools.hpp"
#include "session.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cppautogui::native::parity {

// rsautogui protocol tools.rs NAMES: every tool a step may name (before the
// forbidden ones are removed).
inline constexpr std::array<std::string_view, 27> rsautogui_tool_names{
    "session_status", "displays_list", "display_capture", "window_to_display", "windows_list",
    "window_control", "capture",       "locate",          "click_image",       "click_at",
    "pointer_move",   "drag",          "scroll",          "cursor_position",   "window_wait",
    "app_launch",     "type_text",     "hotkey",          "screensaver",       "ui_snapshot",
    "ui_click",       "ui_set_value",  "ui_wait",         "wait_change",       "drag_path",
    "paste_text",     "run",
};

struct BatchStep {
    std::string tool;
    nlohmann::json arguments; // always an object
};
struct Batch {
    std::vector<BatchStep> steps;
    std::chrono::milliseconds settle{100};
    bool image_last{false};
};

// Decodes and validates `run` arguments: 1..8 steps, settle_ms 0..2000,
// image none|last, no run/app_launch/screensaver step, known tool names,
// object (or absent/null) step arguments. Throws std::invalid_argument for
// undecodable arguments and autogui::Error(InvalidArgument) otherwise.
[[nodiscard]] Batch parse_batch(const nlohmann::json& args);

using StepFn = std::function<ToolResult(const std::string& tool, const nlohmann::json& args)>;

struct BatchOutcome {
    // {"completed","stopped_at" (null or index),"results":[...]}
    nlohmann::json summary;
    // With image_last: the final step's image when the batch completed.
    std::optional<std::string> png_base64{};
};

// batch.rs execute: `check` runs before every step and inside the settle
// waits (between steps only). "$last" as a step's capture_id becomes the
// newest capture_id returned by an earlier step of this batch.
[[nodiscard]] BatchOutcome execute_batch(const Batch& batch, const StepFn& exec,
                                         const Check& check, const Timing& timing);

// The code of the error that ended the batch when it was stopped, fail_safe
// or cancelled; those must surface as an error result.
[[nodiscard]] std::optional<std::string> fatal_code(const nlohmann::json& summary);

// True when a `run` result must be sent with isError: true (its data then
// carries "code"). ToolResult has no error flag, so the MCP endpoint must
// apply this to `run` results; the structured content is still the summary.
[[nodiscard]] bool run_is_error(const ToolResult& result);

// The `run` tool. `dispatch_step` must be Session::call (with depth
// tracking); this function never calls sibling call_* functions itself.
ToolResult call_batch(Session& session, const std::string& name, const nlohmann::json& args,
                      const Check& check,
                      const std::function<ToolResult(const std::string&, const nlohmann::json&)>&
                          dispatch_step);
// Same, with injected timing (tests).
ToolResult call_batch(Session& session, const std::string& name, const nlohmann::json& args,
                      const Check& check,
                      const std::function<ToolResult(const std::string&, const nlohmann::json&)>&
                          dispatch_step,
                      const Timing& timing);

} // namespace cppautogui::native::parity
