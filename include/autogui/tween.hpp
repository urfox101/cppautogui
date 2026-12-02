#pragma once

#include <functional>

namespace autogui {

using Tween = std::function<double(double)>;

namespace tweens {

[[nodiscard]] double linear(double t) noexcept;
[[nodiscard]] double ease_in_quad(double t) noexcept;
[[nodiscard]] double ease_out_quad(double t) noexcept;
[[nodiscard]] double ease_in_out_quad(double t) noexcept;
[[nodiscard]] double ease_in_cubic(double t) noexcept;
[[nodiscard]] double ease_out_cubic(double t) noexcept;
[[nodiscard]] double ease_in_out_cubic(double t) noexcept;

}  // namespace tweens
}  // namespace autogui
