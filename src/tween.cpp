#include "autogui/tween.hpp"

#include <algorithm>

namespace autogui::tweens {

namespace {
[[nodiscard]] constexpr double clamp01(double t) noexcept { return std::clamp(t, 0.0, 1.0); }
}  // namespace

double linear(double t) noexcept { return clamp01(t); }

double ease_in_quad(double t) noexcept {
    t = clamp01(t);
    return t * t;
}

double ease_out_quad(double t) noexcept {
    t = clamp01(t);
    return -t * (t - 2.0);
}

double ease_in_out_quad(double t) noexcept {
    t = clamp01(t);
    t *= 2.0;
    if (t < 1.0) {
        return 0.5 * t * t;
    }
    t -= 1.0;
    return -0.5 * (t * (t - 2.0) - 1.0);
}

double ease_in_cubic(double t) noexcept {
    t = clamp01(t);
    return t * t * t;
}

double ease_out_cubic(double t) noexcept {
    t = clamp01(t) - 1.0;
    return t * t * t + 1.0;
}

double ease_in_out_cubic(double t) noexcept {
    t = clamp01(t) * 2.0;
    if (t < 1.0) {
        return 0.5 * t * t * t;
    }
    t -= 2.0;
    return 0.5 * (t * t * t + 2.0);
}

}  // namespace autogui::tweens
