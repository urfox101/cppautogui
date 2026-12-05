#pragma once
// Pure decision logic of the observation extension tools (zoom, list_apps,
// health_report). Kept free of Win32 calls so tests can drive it directly;
// the tools themselves live in cua_observe.cpp.

#include "session.hpp"
#include "status_tools.hpp"

#include <autogui/types.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cppautogui::native::parity::observe {

// ---- zoom ------------------------------------------------------------------

// Rectangle in pixels of the PNG the agent received. InvalidArgument unless
// width/height are positive and the rectangle lies inside `image`.
void check_zoom_rect(autogui::Size image, std::int32_t x, std::int32_t y, std::int32_t width,
                     std::int32_t height);

// Maps an image rectangle onto the full-resolution frame (floor of the start,
// ceil of the end, so at least one pixel and never outside the frame).
[[nodiscard]] autogui::Rect frame_rect(autogui::Rect source, autogui::Size image,
                                       autogui::Size frame);

// The proof must be the latest one, match id and exactly one of
// target/display, and be fresh. Same errors as the pointer tools; the proof
// is only read, never consumed.
void check_zoom_proof(const std::optional<CaptureProof>& proof,
                      const std::optional<std::string>& target,
                      const std::optional<std::string>& display, std::string_view id,
                      std::chrono::steady_clock::time_point now);

// ---- list_apps -------------------------------------------------------------

struct AppWindow {
    std::uint32_t pid{0};
    std::string process{};            // executable base name, may be empty
    std::optional<std::string> path{}; // nullopt when access was denied
    std::string title{};
    bool foreground{false};
};

inline constexpr std::size_t max_titles = 5;
inline constexpr std::size_t max_title_chars = 120;

// At most `max_title_chars` Unicode code points of valid UTF-8; longer text
// ends with "...".
[[nodiscard]] std::string truncate_title(std::string_view title);
// One entry per pid: {pid, process, path, windows, titles, foreground},
// sorted by process name (case-insensitive), then pid. Empty titles are
// counted as windows but not listed.
[[nodiscard]] json group_apps(const std::vector<AppWindow>& windows);

// ---- health_report ---------------------------------------------------------

struct ProbeFailure {
    std::string probe;
    std::string detail;
};

struct HealthFacts {
    bool stopped{false};
    std::optional<bool> elevated{};
    std::optional<bool> uia_available{};
    std::string dpi_awareness{}; // empty when unknown
    std::optional<bool> screensaver_active{};
    std::vector<status::Finding> session_findings{};
    std::vector<ProbeFailure> failures{};
};

// {code, hint} entries, unique by code, in a stable order.
[[nodiscard]] json health_problems(const HealthFacts& facts);

} // namespace cppautogui::native::parity::observe
