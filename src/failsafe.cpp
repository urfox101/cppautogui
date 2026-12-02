#include "autogui/failsafe.hpp"

#include <algorithm>
#include <string>

#include "autogui/error.hpp"

namespace autogui::failsafe {

bool triggered(const Settings& settings, Point pos) noexcept {
    if (!settings.failsafe) {
        return false;
    }
    return std::any_of(settings.failsafe_points.begin(), settings.failsafe_points.end(),
                       [pos](Point corner) { return corner == pos; });
}

void check(const Settings& settings, Point pos) {
    if (triggered(settings, pos)) {
        throw Error(ErrorCode::FailSafe,
                    "fail-safe triggered at corner (" + std::to_string(pos.x) + ", " +
                        std::to_string(pos.y) + ")");
    }
}

}  // namespace autogui::failsafe
