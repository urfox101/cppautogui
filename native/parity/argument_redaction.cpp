#include "argument_redaction.hpp"

#include <autogui/mcp_session.hpp>

#include <string>

namespace cppautogui::native::parity {
namespace {

using nlohmann::json;
constexpr std::size_t max_argument_bytes = 8 * 1024;
constexpr std::size_t max_string_chars = 300;
constexpr std::size_t max_array_items = 256;

bool utf8_lead(char ch) noexcept {
    return (static_cast<unsigned char>(ch) & 0xC0U) != 0x80U;
}

std::string clip_string(std::string_view value) {
    std::size_t chars = 0;
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (utf8_lead(value[index]) && chars++ == max_string_chars) {
            return std::string(value.substr(0, index)) + "\xE2\x80\xA6";
        }
    }
    return std::string(value);
}

std::string text_length(std::string_view value) {
    std::size_t chars = 0;
    for (const char ch : value) {
        chars += utf8_lead(ch);
    }
    std::string count = "[";
    count += std::to_string(chars);
    count += " chars]";
    return count;
}

const json* field(const json& value, std::string_view key) {
    const auto it = value.find(key);
    return it == value.end() ? nullptr : &*it;
}

const json* properties_for(const json& catalog, std::string_view name) {
    for (const auto& tool : catalog) {
        if (tool.at("name") == name) {
            return field(tool.at("inputSchema"), "properties");
        }
    }
    return nullptr;
}

// Retain only schema-declared fields. Even a malformed request must not
// inject arbitrary object keys or values into the action log.
json log_value(const json& value, const json& schema) {
    const auto* kind = field(schema, "type");
    if (!kind || !kind->is_string()) {
        return nullptr;
    }
    const auto& type = kind->get_ref<const std::string&>();
    if (type == "string" && value.is_string()) {
        return clip_string(value.get_ref<const std::string&>());
    }
    if ((type == "integer" && value.is_number_integer()) ||
        (type == "number" && value.is_number()) || (type == "boolean" && value.is_boolean())) {
        return value;
    }
    if (type == "array" && value.is_array() && schema.contains("items")) {
        if (value.size() > max_array_items) {
            return {{"truncated_items", value.size()}};
        }
        json array = json::array();
        for (const auto& item : value) {
            array.push_back(log_value(item, schema.at("items")));
        }
        return array;
    }
    if (type == "object" && value.is_object() && schema.contains("properties")) {
        json object = json::object();
        for (const auto& [key, property] : schema.at("properties").items()) {
            if (const auto* item = field(value, key)) {
                object[key] = log_value(*item, property);
            }
        }
        return object;
    }
    return nullptr;
}

json safe_arguments(std::string_view name, const json& args, const json& catalog,
                    const json* fallback, std::size_t depth);

json log_steps(const json& steps, const json& catalog, const json* fallback,
               std::size_t depth) {
    if (!steps.is_array() || depth >= autogui::kMaxRunNestingDepth) {
        return nullptr;
    }
    if (steps.size() > 8) {
        return {{"truncated_items", steps.size()}};
    }
    json result = json::array();
    for (const auto& step : steps) {
        const auto* tool = field(step, "tool");
        if (!tool || !tool->is_string()) {
            result.push_back(nullptr);
            continue;
        }
        // The same sanitizer handles nested rsautogui and flattened SDK steps.
        const auto* nested = field(step, "arguments");
        const auto& name = tool->get_ref<const std::string&>();
        const bool known = properties_for(catalog, name) || (fallback && properties_for(*fallback, name));
        result.push_back({{"tool", known ? name : "<unknown>"},
                          {"arguments", safe_arguments(name, nested ? *nested : step, catalog,
                                                       fallback, depth + 1)}});
    }
    return result;
}

json safe_arguments(std::string_view name, const json& args, const json& catalog,
                    const json* fallback, std::size_t depth) {
    const auto* primary = properties_for(catalog, name);
    const auto* legacy = fallback ? properties_for(*fallback, name) : nullptr;
    json logged = json::object();
    if ((!primary && !legacy) || !args.is_object()) {
        return logged;
    }
    for (const auto& [key, value] : args.items()) {
        const auto* schema = primary ? field(*primary, key) : nullptr;
        if (!schema && legacy) {
            schema = field(*legacy, key);
        }
        if (!schema) {
            continue;
        }
        if (key == "text" || (name == "clipboard_write" && key == "value")) {
            logged[key] = value.is_string() ? json(text_length(value.get_ref<const std::string&>()))
                                            : json(nullptr);
        } else if (name == "app_launch" && key == "args") {
            logged[key] = value.is_array() ? json("[" + std::to_string(value.size()) + " args]")
                                           : json(nullptr);
        } else if (name == "run" && key == "steps") {
            logged[key] = log_steps(value, catalog, fallback, depth);
        } else {
            logged[key] = log_value(value, *schema);
        }
    }
    return logged;
}

} // namespace

json redact_tool_arguments(std::string_view name, const json& args, const json& catalog,
                           const json* fallback) {
    auto logged = safe_arguments(name, args, catalog, fallback, 0);
    const auto bytes = logged.dump().size();
    if (bytes > max_argument_bytes) {
        return {{"truncated_bytes", bytes}};
    }
    return logged;
}

} // namespace cppautogui::native::parity
