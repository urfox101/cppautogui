#pragma once
#include <nlohmann/json.hpp>
#include <string>

namespace cppautogui::native {
// The cppautogui 0.3.2 definitions; validates calls on the legacy route.
const nlohmann::json& tool_catalog();
// What tools/list returns: the 27 rsautogui definitions, then screen_size.
const nlohmann::json& served_catalog();
void validate_arguments(const std::string& name, const nlohmann::json& arguments);
}
