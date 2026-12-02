#pragma once
// Strict argument decoding that mimics serde's `#[serde(deny_unknown_fields)]`
// structs as used by rsautogui MCP tools (mcp/errors.rs invalid_arguments):
// unknown fields, wrong types and missing fields all become
// ErrorCode::InvalidArgument with the text "invalid tool arguments: <serde
// message>". Keys are visited in sorted order because serde_json's default
// Map is a BTreeMap, so the first offending key matches rsautogui.

#include <autogui/error.hpp>

#include <nlohmann/json.hpp>

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>

namespace cppautogui::native::parity::args {

enum class Kind { String, Bool, Number };

struct Field {
    std::string_view name;
    Kind kind;
    bool required;
};

[[noreturn]] inline void invalid(const std::string& detail) {
    throw autogui::Error(autogui::ErrorCode::InvalidArgument, "invalid tool arguments: " + detail);
}

// serde's `Unexpected` display for a JSON value.
[[nodiscard]] inline std::string describe(const nlohmann::json& value) {
    if (value.is_null()) {
        return "null";
    }
    if (value.is_boolean()) {
        return std::string("boolean `") + (value.get<bool>() ? "true" : "false") + "`";
    }
    if (value.is_number_unsigned()) {
        return "integer `" + std::to_string(value.get<unsigned long long>()) + "`";
    }
    if (value.is_number_integer()) {
        return "integer `" + std::to_string(value.get<long long>()) + "`";
    }
    if (value.is_number_float()) {
        return "floating point `" + value.dump() + "`";
    }
    if (value.is_string()) {
        return "string " + value.dump();
    }
    if (value.is_array()) {
        return "sequence";
    }
    return "map";
}

[[nodiscard]] inline std::string_view expected(Kind kind) noexcept {
    switch (kind) {
    case Kind::String:
        return "a string";
    case Kind::Bool:
        return "a boolean";
    case Kind::Number:
        return "f64";
    }
    return "a value";
}

[[nodiscard]] inline bool matches(Kind kind, const nlohmann::json& value) noexcept {
    switch (kind) {
    case Kind::String:
        return value.is_string();
    case Kind::Bool:
        return value.is_boolean();
    case Kind::Number:
        return value.is_number();
    }
    return false;
}

// Validates `arguments` against `fields` and returns the object with null
// optional fields removed (serde reads null as None).
[[nodiscard]] inline nlohmann::json decode(const nlohmann::json& arguments,
                                           std::string_view struct_name,
                                           std::initializer_list<Field> fields) {
    if (!arguments.is_object()) {
        invalid("invalid type: " + describe(arguments) + ", expected struct " +
                std::string(struct_name));
    }
    nlohmann::json out = nlohmann::json::object();
    for (const auto& [key, value] : arguments.items()) {
        const Field* field = nullptr;
        for (const Field& candidate : fields) {
            if (candidate.name == key) {
                field = &candidate;
            }
        }
        if (field == nullptr) {
            std::string list;
            std::size_t index = 0;
            for (const Field& candidate : fields) {
                list += (index++ == 0 ? "`" : ", `") + std::string(candidate.name) + "`";
            }
            invalid("unknown field `" + key + "`, expected " +
                    (fields.size() > 1 ? "one of " : "") + list);
        }
        if (value.is_null() && !field->required) {
            continue;
        }
        if (!matches(field->kind, value)) {
            invalid("invalid type: " + describe(value) + ", expected " +
                    std::string(expected(field->kind)));
        }
        out[key] = value;
    }
    for (const Field& field : fields) {
        if (field.required && !out.contains(std::string(field.name))) {
            invalid("missing field `" + std::string(field.name) + "`");
        }
    }
    return out;
}

} // namespace cppautogui::native::parity::args
