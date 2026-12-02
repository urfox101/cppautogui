#pragma once

#include <chrono>
#include <vector>

#include "autogui/types.hpp"

namespace autogui {

struct Settings {
    std::chrono::milliseconds pause{100};
    bool failsafe{true};
    std::vector<Point> failsafe_points{};
    std::chrono::milliseconds minimum_duration{0};
    std::chrono::milliseconds darwin_catch_up{10};
    bool stop_key{true};

    [[nodiscard]] static Settings for_screen(std::int32_t width, std::int32_t height) {
        const std::int32_t max_x = width > 0 ? width - 1 : 0;
        const std::int32_t max_y = height > 0 ? height - 1 : 0;
        Settings s{};
        s.failsafe_points = {
            Point{0, 0},
            Point{max_x, 0},
            Point{0, max_y},
            Point{max_x, max_y},
        };
        return s;
    }

    [[nodiscard]] static Settings defaults() { return for_screen(1920, 1080); }
};

}  // namespace autogui
