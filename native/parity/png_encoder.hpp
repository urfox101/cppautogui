#pragma once
// Seam between the capture tools and a PNG encoder. png_encoder_wic.cpp
// implements it with WIC; an integration may bind it to another encoder
// (for example cppautogui::native::encode_capture_png) instead.

#include <autogui/types.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>

namespace cppautogui::native::parity {

struct EncodedPng {
    autogui::Size image;    // size of the encoded PNG
    std::string png_base64; // standard base64, no line breaks
};

// rsautogui mcp/capture.rs agent_image: the frame itself, or a copy at most
// `max_width` wide (only ever downscaled) with height
// round(height * max_width / width), at least 1.
[[nodiscard]] inline autogui::Size agent_image_size(std::uint32_t width, std::uint32_t height,
                                                    std::optional<std::uint32_t> max_width) {
    if (!max_width || width <= *max_width) {
        return {static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)};
    }
    const auto scaled = (static_cast<std::uint64_t>(height) * *max_width + width / 2) / width;
    return {static_cast<std::int32_t>(*max_width),
            static_cast<std::int32_t>(std::max<std::uint64_t>(scaled, 1))};
}

// Encodes `frame` (RGB8, already validated by the caller) losslessly, after
// downscaling to agent_image_size(..., max_width). The caller validates the
// max_width range (256..16384). Throws autogui::Error: InvalidArgument
// "PNG exceeds 12 MiB; request a smaller region" for an oversized result,
// Screenshot for encoder failures.
[[nodiscard]] EncodedPng encode_png(const autogui::Screenshot& frame,
                                    std::optional<std::uint32_t> max_width);

} // namespace cppautogui::native::parity
