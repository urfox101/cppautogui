#pragma once
// Explicit Windows displays, including monitors supplied by an IDD driver.
// Port of rsautogui src/display.rs (commit 3e52013, xcap 0.9.8 GDI path).
// A Display is a topology snapshot: re-enumerate after reconnecting, moving,
// resizing or changing the primary monitor; stale snapshots fail closed.
// All coordinates are Windows virtual-desktop physical pixels (left/top may
// be negative); every native call runs under a per-monitor-v2 thread DPI
// context, so the process DPI awareness does not matter.

#include <autogui/types.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace cppautogui::native::parity {

class Display {
  public:
    Display(std::uint32_t id, std::string name, std::string friendly_name, autogui::Rect bounds,
            bool primary);

    // Active displays. Throws autogui::Error(Screenshot) when enumeration fails.
    [[nodiscard]] static std::vector<Display> all();

    // The HMONITOR value truncated to 32 bits (as xcap's Monitor::id).
    [[nodiscard]] std::uint32_t id() const noexcept { return id_; }
    // Windows device name such as \\.\DISPLAY2 (UTF-8).
    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    [[nodiscard]] const std::string& friendly_name() const noexcept { return friendly_name_; }
    [[nodiscard]] autogui::Rect bounds() const noexcept { return bounds_; }
    [[nodiscard]] bool is_primary() const noexcept { return primary_; }

    // Half-open containment in 64-bit arithmetic.
    [[nodiscard]] bool contains(autogui::Point point) const noexcept;

    // Throws autogui::Error(Screenshot, "selected display disconnected or
    // changed; enumerate displays again") unless a display with the same id,
    // name, bounds and primary flag is still active.
    void validate() const;

    // Captures `region` (desktop physical pixels; must fit inside bounds()).
    // Throws InvalidArgument for a bad region before any native call.
    [[nodiscard]] autogui::Screenshot capture(autogui::Rect region) const;

    bool operator==(const Display&) const = default;

  private:
    std::uint32_t id_;
    std::string name_;
    std::string friendly_name_;
    autogui::Rect bounds_;
    bool primary_;
};

// Moves the shared cursor to a physical desktop point with one absolute
// SendInput over the virtual desktop (rsautogui display.rs move_cursor).
// Throws InvalidArgument when the point is outside every active display.
void move_cursor_desktop(autogui::Point point);

// Converts `pixels` packed BGRA pixels to packed RGB (alpha dropped), as the
// capture does. SSSE3 when the CPU has it; the result does not depend on it.
void bgra_to_rgb(const std::uint8_t* bgra, std::size_t pixels, std::uint8_t* rgb) noexcept;

} // namespace cppautogui::native::parity
