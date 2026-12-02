#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace autogui::clipboard {

[[nodiscard]] std::optional<std::string> get_text();
void set_text(std::string_view utf8);

}  // namespace autogui::clipboard
