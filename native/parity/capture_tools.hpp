#pragma once
// `display_capture` and the window-target `capture`, plus the helpers they
// share with the pointer tools. Port of rsautogui mcp/capture.rs and the
// cli/mod.rs helpers `active`, `screen_region` and `capture_region`.

#include "session.hpp"

#include <autogui/gui.hpp>
#include <autogui/types.hpp>
#include <autogui/window.hpp>

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>

namespace cppautogui::native::parity {

// {"left","top","width","height"}
[[nodiscard]] nlohmann::json rect_json(autogui::Rect rect);
// displays_list entry without the "display" key.
[[nodiscard]] nlohmann::json display_info(const Display& display);

// Rust Rect::intersect: nullopt when either side or the overlap is empty.
[[nodiscard]] std::optional<autogui::Rect> intersect(autogui::Rect a, autogui::Rect b) noexcept;
// Rust Rect::contains: half-open, 64-bit arithmetic.
[[nodiscard]] bool contains(autogui::Rect rect, std::int64_t x, std::int64_t y) noexcept;
// Rust Screenshot::region: the clipped sub-image; InvalidArgument when the
// rectangle does not intersect the image.
[[nodiscard]] autogui::Screenshot crop(const autogui::Screenshot& frame, autogui::Rect rect);

// InvalidArgument "max_width must be 256..16384" for an out-of-range value.
void check_max_width(std::optional<std::uint32_t> max_width);
// Adds "image" {"width","height"} and "scale" (image width / region width).
void image_metadata(nlohmann::json& metadata, autogui::Size image, autogui::Rect region);

// AutoGui::check_safety (stop chord, corner fail-safe) in physical pixels.
void safety(autogui::AutoGui& gui);
// PermissionDenied "target window lost foreground focus" unless the window
// is the foreground window and not minimized.
void active(const autogui::Window& window);
// The window rectangle clipped to the display (default: the primary monitor).
[[nodiscard]] autogui::Rect screen_region(autogui::AutoGui& gui, const autogui::Window& window,
                                          const Display* display);
// Pixels of `region`, from the display or (no display) the primary monitor.
[[nodiscard]] autogui::Screenshot capture_region(autogui::AutoGui& gui, const Display* display,
                                                 autogui::Rect region);

// The tools. Both set session.capture to the new proof on success.
ToolResult display_capture(Session& session, const nlohmann::json& args, const Check& check);
ToolResult capture_window(Session& session, const nlohmann::json& args, const Check& check);

} // namespace cppautogui::native::parity
