#pragma once
// Capture-bound pointer input: click_at, scroll, pointer_move, drag and
// drag_path for window-target and display proofs. Port of rsautogui
// mcp/pointer.rs, mcp/input.rs and the AutoGui mouse helpers they rely on
// (move_to_display, drag_path) from src/mouse.rs.

#include "session.hpp"

#include <autogui/gui.hpp>
#include <autogui/types.hpp>
#include <autogui/window.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cppautogui::native::parity {

// One image axis mapped into the captured region: the centre of image pixel
// v lands in region pixel floor((v + 0.5) * desktop / image).
[[nodiscard]] std::int32_t scale_axis(std::int32_t v, std::int32_t image,
                                      std::int32_t desktop) noexcept;

// The up-to-32x32 neighbourhood of `point` (desktop pixels) inside the
// proof region, and the proof's full-resolution pixels of it.
struct Patch {
    autogui::Rect region;
    autogui::Screenshot pixels;
};
[[nodiscard]] Patch proof_patch(const CaptureProof& proof, autogui::Point point);

// Pre-input verification (CaptureProof::verify): freshness, display
// topology, window focus/geometry (window proofs only) and the pixel patch
// around `point`, before and after the patch comparison.
void proof_verify(const CaptureProof& proof, Session& session, const autogui::Window* window,
                  const Display* display, autogui::Point point, const Check& check);

// "left" (default), "right" or "middle"; InvalidArgument otherwise.
[[nodiscard]] autogui::MouseButton parse_button(const std::optional<std::string>& name);
[[nodiscard]] std::string_view button_name(autogui::MouseButton button) noexcept;

// `steps` (at least 1) points on the segment, ending exactly at `to`.
[[nodiscard]] std::vector<autogui::Point> drag_path(autogui::Point from, autogui::Point to,
                                                    std::int32_t steps);
// `total` split by segment length, or equally when every segment is empty.
[[nodiscard]] std::vector<std::chrono::nanoseconds>
path_durations(const std::vector<autogui::Point>& points, std::chrono::nanoseconds total);

// Sleeps in slices of at most 16 ms, calling `poll` before each slice and
// once at the end; the first exception propagates at once.
void sleep_sliced(std::chrono::nanoseconds duration, const std::function<void()>& poll);

// Splits UTF-8 text into chunks of at most 32 code points.
void type_chunks(std::string_view text, const std::function<void(std::string_view)>& send);

// The corner fail-safe on the current (physical) cursor position.
void failsafe(autogui::AutoGui& gui);

// AutoGui::move_to_display: validated, read back within 100 ms, then the
// configured pause; throws Input when the cursor does not settle on `point`.
void move_to_display(autogui::AutoGui& gui, const Display& display, autogui::Point point,
                     const Check& check = {});

// AutoGui::drag_path on the primary monitor: move to points[0], hold
// `button`, move through the rest with per-segment durations, release on
// every exit path. InvalidArgument unless 2..256 points.
void gui_drag_path(autogui::AutoGui& gui, const std::vector<autogui::Point>& points,
                   std::chrono::nanoseconds duration, autogui::MouseButton button,
                   const Check& check = {});

} // namespace cppautogui::native::parity
