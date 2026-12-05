#include "catalog.hpp"
#include "catalog_data.hpp"
#include "parity/cua_tools.hpp"
#include "parity/session.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace cppautogui::native {
using nlohmann::json;

const json& tool_catalog() {
    static const auto catalog = json::parse(tool_definitions);
    return catalog;
}

const json& served_catalog() {
    static const auto catalog = [] {
        auto tools = parity::Session::definitions();
        for (const auto& tool : tool_catalog()) {
            if (tool.at("name") == "screen_size") tools.push_back(tool);
        }
        // trycua/cua-inspired extensions follow screen_size.
        for (const auto& tool : parity::cua_definitions()) tools.push_back(tool);
        return tools;
    }();
    return catalog;
}

namespace {
// Only the schema vocabulary used in our checked-in tool catalog is needed here.
void check(const json& value, const json& schema, const std::string& path) {
    const auto& type = schema.at("type");
    const auto reject = [&](const char* why) { throw std::invalid_argument(path + " " + why); };
    if (type == "object") {
        if (!value.is_object()) reject("must be an object");
        const auto& props = schema.at("properties");
        for (const auto& field : schema.value("required", std::vector<std::string>{})) {
            if (!value.contains(field)) throw std::invalid_argument(path + " requires " + field);
        }
        for (const auto& [field, item] : value.items()) {
            if (props.contains(field)) check(item, props.at(field), path + "." + field);
            else if (!schema.value("additionalProperties", true)) reject("has an unknown argument");
        }
    } else if (type == "array") {
        if (!value.is_array() || value.size() < schema.value("minItems", 0U)
            || value.size() > schema.value("maxItems", std::numeric_limits<unsigned>::max()))
            reject("has an invalid array size or type");
        for (const auto& item : value) check(item, schema.at("items"), path + "[]");
    } else if (type == "integer") {
        if (!value.is_number_integer()) reject("must be an integer");
        // Check signed and unsigned JSON integers before conversion to the SDK's int32 coordinates.
        if (value.is_number_unsigned() && value.get<std::uint64_t>() > INT32_MAX) reject("is out of range");
        const auto n = value.get<std::int64_t>();
        if (n < schema.value("minimum", INT32_MIN) || n > schema.value("maximum", INT32_MAX))
            reject("is out of range");
    } else if (type == "string") {
        if (!value.is_string() || value.get_ref<const std::string&>().size() < schema.value("minLength", 0U))
            reject("must be a valid string");
        if (schema.contains("enum")) {
            const auto& allowed = schema.at("enum");
            if (std::find(allowed.begin(), allowed.end(), value) == allowed.end())
                reject("is not an allowed value");
        }
    } else {
        throw std::logic_error("Unhandled tool schema type");
    }
}
}

void validate_arguments(const std::string& name, const json& arguments) {
    for (const auto& tool : tool_catalog()) {
        if (tool.at("name") == name) {
            check(arguments, tool.at("inputSchema"), name);
            return;
        }
    }
    throw std::invalid_argument("Unknown tool; see tools/list");
}
}
