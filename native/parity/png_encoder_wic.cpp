#include "png_encoder.hpp"

#include "../wic_png.hpp"

#include <autogui/error.hpp>

#include <cstddef>

namespace cppautogui::native::parity {

EncodedPng encode_png(const autogui::Screenshot& frame, std::optional<std::uint32_t> max_width) {
    const auto width = frame.width();
    const auto height = frame.height();
    if (width == 0 || height == 0 ||
        frame.pixels().size() != static_cast<std::size_t>(width) * height * 3) {
        throw autogui::Error(autogui::ErrorCode::InvalidArgument, "invalid frame");
    }
    const auto size = agent_image_size(width, height, max_width);
    return {size, wic_png::encode(frame, size, wic_png::Encoding::parity)};
}

} // namespace cppautogui::native::parity
