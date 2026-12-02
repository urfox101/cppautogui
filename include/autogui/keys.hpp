#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace autogui::keys {

[[nodiscard]] std::optional<std::string> normalize(std::string_view name);
[[nodiscard]] bool is_known(std::string_view canonical) noexcept;

}  // namespace autogui::keys
