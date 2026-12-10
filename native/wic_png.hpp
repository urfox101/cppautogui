#pragma once

#include <autogui/types.hpp>

#include <string>

namespace cppautogui::native::wic_png {

enum class Encoding { legacy, parity };

// Both callers validate the source and calculate its final size before encoding.
[[nodiscard]] std::string encode(const autogui::Screenshot& frame, autogui::Size size,
                                 Encoding encoding);

} // namespace cppautogui::native::wic_png
