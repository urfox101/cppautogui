#pragma once

#include "autogui/settings.hpp"
#include "autogui/types.hpp"

namespace autogui::failsafe {

[[nodiscard]] bool triggered(const Settings& settings, Point pos) noexcept;
void check(const Settings& settings, Point pos);

}  // namespace autogui::failsafe
