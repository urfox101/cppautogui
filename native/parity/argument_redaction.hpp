#pragma once

#include <string_view>

#include <nlohmann/json.hpp>

namespace cppautogui::native::parity {

// Returns bounded, log-safe arguments. Catalogs are arrays of MCP tool
// definitions. Unknown tools/fields and malformed values never expose raw data.
[[nodiscard]] nlohmann::json redact_tool_arguments(
    std::string_view name, const nlohmann::json& args, const nlohmann::json& catalog,
    const nlohmann::json* fallback = nullptr);

} // namespace cppautogui::native::parity
