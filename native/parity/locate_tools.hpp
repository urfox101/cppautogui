#pragma once
// Pure, separately testable parts of the locate / click_image tools. Port of
// rsautogui crates/control/src/mcp/locate.rs, cli::{active, screen_region,
// locate_target} and the observable behaviour of src/locate.rs +
// src/locate/confidence.rs. `call_locate` itself is declared in session.hpp.

#include <autogui/error.hpp>
#include <autogui/types.hpp>
#include <autogui/window.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cppautogui::native::parity {

// Called at cancellation points; throws to abort (same shape as session.hpp's Check).
using LocateCheck = std::function<void()>;

inline constexpr std::uintmax_t kMaxTemplateBytes = 32ULL * 1024 * 1024;
inline constexpr std::uint64_t kMaxTemplatePixels = 4'194'304;
inline constexpr double kDefaultConfidence = 0.95;
inline constexpr double kDefaultTimeoutSeconds = 5.0;

// Decoded `locate` / `click_image` arguments (mcp/locate.rs `Search`).
struct SearchArgs {
    std::string target;
    std::optional<std::string> display;
    std::string template_path;
    std::optional<double> confidence;
    std::optional<bool> exact;
    std::optional<double> timeout;
    std::optional<double> scale;
};

// Rejects unknown fields and wrong types like serde (deny_unknown_fields).
[[nodiscard]] SearchArgs parse_search_args(const nlohmann::json& arguments);

// Validated numeric options. `confidence` is nullopt for exact matching.
struct SearchPlan {
    double timeout_seconds{kDefaultTimeoutSeconds};
    std::optional<float> confidence;
    double scale{1.0};
};

// timeout 0..30, exact/confidence exclusivity, confidence 0..1 (in Rust's order).
[[nodiscard]] SearchPlan plan_search(const SearchArgs& args);

// Rust's Path::is_absolute on Windows: a prefix (drive, UNC or verbatim) plus a root.
[[nodiscard]] bool is_absolute_windows_path(std::string_view path) noexcept;
// "template must be an absolute local image path" unless absolute; converts UTF-8.
[[nodiscard]] std::filesystem::path template_file(const std::string& utf8);
// Io error when the file is unreadable, InvalidArgument above 32 MiB.
void check_template_file_size(const std::filesystem::path& path);
// InvalidArgument "template exceeds 4 megapixels".
void check_template_pixels(const autogui::Screenshot& image);

[[nodiscard]] std::optional<autogui::Rect> intersect(const autogui::Rect& a, const autogui::Rect& b);

// All hits of `needle` in `haystack` in rsautogui order, coordinates relative
// to `haystack`. `confidence` nullopt means exact pixel equality. Throws
// InvalidArgument for empty or oversized needles and confidence outside 0..1.
[[nodiscard]] std::vector<autogui::Rect> locate_matches(const autogui::Screenshot& haystack,
                                                        const autogui::Screenshot& needle,
                                                        std::optional<float> confidence,
                                                        const LocateCheck& check);

// Non-maximum suppression used by rsautogui (IoU > 0.3 against kept hits).
[[nodiscard]] std::vector<autogui::Rect> suppress_overlap(std::vector<autogui::Rect> hits,
                                                          const LocateCheck& check);

// Exact pixel-equality search in rsautogui order (raster order, overlapping
// hits suppressed with IoU > 0.3). The SDK's exact matcher suppresses
// overlaps differently (it keeps only disjoint hits), so it is not used.
[[nodiscard]] std::vector<autogui::Rect> locate_exact(const autogui::Screenshot& haystack,
                                                      const autogui::Screenshot& needle,
                                                      bool grayscale, const LocateCheck& check);

// Direct port of the correlation scorer, used for small searches, flat
// templates and confidence 0; exposed so tests can compare it with the SDK.
[[nodiscard]] std::vector<autogui::Rect> locate_matches_reference(
    const autogui::Screenshot& haystack, const autogui::Screenshot& needle, bool grayscale,
    float threshold, const LocateCheck& check);

// cli::active: PermissionDenied "target window lost foreground focus" unless
// the window is foreground and not minimized.
void ensure_active(const autogui::Window& window);

// What locate_target needs from the desktop; faked in tests.
struct TargetProbe {
    std::function<void()> require_active;                          // cli::active
    std::function<bool()> is_active;                               // window.is_active
    std::function<autogui::Rect()> window_rect;                    // window.box_rect
    std::function<autogui::Rect()> region;                         // cli::screen_region
    std::function<autogui::Screenshot(autogui::Rect)> capture;     // cli::capture_region
    std::function<std::chrono::steady_clock::time_point()> now;
    std::function<void(std::chrono::nanoseconds)> sleep;
};

struct TargetHit {
    autogui::Rect found;         // desktop pixels
    autogui::Rect window_bounds; // window rect during the match
};

// cli::locate_target: polls until exactly one match is found while the window
// stays active and unmoved. Throws ImageNotFound after `timeout`, and
// InvalidArgument "multiple image matches; use a more distinctive template".
[[nodiscard]] TargetHit locate_target(const TargetProbe& probe, const autogui::Screenshot& needle,
                                      std::optional<float> confidence,
                                      std::chrono::duration<double> timeout,
                                      const LocateCheck& check);

// The result object of mcp/locate.rs.
[[nodiscard]] nlohmann::json locate_result(const autogui::Rect& found, bool clicked,
                                           const std::optional<std::string>& display);

} // namespace cppautogui::native::parity
