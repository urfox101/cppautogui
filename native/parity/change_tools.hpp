#pragma once
// `wait_change`: read-only visual change wait. Port of rsautogui
// crates/control/src/mcp/change.rs (commit 3e52013). Frame comparison uses
// the SDK's autogui::diff_frames, verified against rsautogui src/diff.rs
// (ratio, bounds, exclusive per-channel tolerance, size mismatch, empty
// frames) in tests/batch_test.cpp.
//
// The polling loop is separated from desktop I/O (frames come from a
// callback, time from a Timing) so it is testable with synthetic frames.

#include "session.hpp"

#include <autogui/types.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace cppautogui::native::parity {

// Clock and sleep used by the waits of wait_change, run and screensaver.
// Tests inject a fake clock whose sleep advances it.
struct Timing {
    std::function<std::chrono::steady_clock::time_point()> now;
    std::function<void(std::chrono::nanoseconds)> sleep;

    // std::chrono::steady_clock and std::this_thread::sleep_for.
    [[nodiscard]] static Timing real();
};

// rsautogui mcp/input.rs sleep_sliced: calls `poll`, then sleeps at most
// 16 ms, until `duration` has passed (poll runs at least once, also for a
// zero duration). An empty `poll` is a no-op; the first exception propagates.
void paced_sleep(std::chrono::nanoseconds duration, const Check& poll, const Timing& timing);

// Decoded and validated wait_change arguments (change.rs parse).
struct ChangePoll {
    double threshold{0.01};
    std::uint8_t tolerance{8};
    std::chrono::nanoseconds timeout{std::chrono::seconds{5}};
    std::chrono::milliseconds settle{0};
    std::chrono::milliseconds interval{100};
};
struct ChangeRequest {
    std::optional<std::string> target{};
    std::optional<std::string> display{};
    std::optional<autogui::Rect> region{}; // image-relative crop
    ChangePoll poll{};
};
// Throws std::invalid_argument for undecodable arguments (serde wording) and
// autogui::Error(InvalidArgument) for out-of-range values, before any I/O.
[[nodiscard]] ChangeRequest parse_change(const nlohmann::json& args);

// One polled frame: the pixels, or nullopt when the target window lost the
// foreground (which counts as a change after the baseline).
using ChangeFrame = std::optional<autogui::Screenshot>;

struct ChangeOutcome {
    // "foreground_lost" or "resized" when the change was not a pixel diff.
    std::optional<std::string> reason{};
    bool changed{false};
    // Ratio that triggered the change, or the largest ratio seen.
    double ratio{0.0};
    std::optional<autogui::Rect> bounds{};
    std::uint64_t elapsed_ms{0};
};

// change.rs poll_change: settle, take the baseline, then compare a new frame
// every `interval` until the diff ratio is above zero and reaches
// `threshold`, or `timeout` passes (changed=false, the largest ratio seen).
// `check` runs before every wait slice. A lost foreground at the baseline
// throws PermissionDenied "target window lost foreground focus".
[[nodiscard]] ChangeOutcome poll_change(const std::function<ChangeFrame()>& frame,
                                        const ChangePoll& poll, const Check& check,
                                        const Timing& timing);

// {"changed","ratio","bounds" (null or rect),"elapsed_ms"} plus "reason"
// when set.
[[nodiscard]] nlohmann::json change_result(const ChangeOutcome& outcome);

// The `wait_change` tool. Never sends input; does not touch session.capture.
ToolResult call_change(Session& session, const std::string& name, const nlohmann::json& args,
                       const Check& check);
// Same, with injected timing (tests).
ToolResult call_change(Session& session, const std::string& name, const nlohmann::json& args,
                       const Check& check, const Timing& timing);

} // namespace cppautogui::native::parity
