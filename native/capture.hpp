#pragma once

#include <autogui/types.hpp>

#include <cstdint>
#include <optional>
#include <string>

namespace cppautogui::native {

struct CaptureGeometry {
    autogui::Rect source;
    autogui::Size image;
};

struct EncodedCapture {
    CaptureGeometry geometry;
    std::string png_base64;
};

// max_width may only downscale and must be between 256 and 16384 when supplied.
// Captures are limited to 16,777,216 source pixels and 12 MiB of encoded PNG.
[[nodiscard]] EncodedCapture encode_capture_png(
    const autogui::Screenshot& screenshot, autogui::Point origin,
    std::optional<std::uint32_t> max_width = std::nullopt);

// Map the center of an encoded pixel into its corresponding source pixel.
[[nodiscard]] autogui::Point map_image_point(const CaptureGeometry& geometry,
                                            autogui::Point point);

enum class DpiAwareness { per_monitor_v2, per_monitor_v1, system };

// Call on the startup thread before using any DPI-sensitive API.
[[nodiscard]] DpiAwareness initialize_process_dpi();

} // namespace cppautogui::native
