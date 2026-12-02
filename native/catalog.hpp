#pragma once
#include <nlohmann/json.hpp>
#include <string>

namespace cppautogui::native {
const nlohmann::json& tool_catalog();
void validate_arguments(const std::string& name, const nlohmann::json& arguments);
}
