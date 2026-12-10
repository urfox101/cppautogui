#pragma once
// Agent-facing errors and argument decoding. Port of rsautogui
// crates/control/src/mcp/errors.rs plus protocol/src/errors.rs (ToolError)
// and the serde `deny_unknown_fields` decoding used by every tool.
//
// The C++ autogui::Error has no payload, so the Rust variant is recovered
// from the code and the message: messages are reported in Rust's Display
// form ("invalid argument: ...", "permission denied: ...", fixed texts for
// payload-free variants), Io errors are classified by message (timed out,
// not found, access denied), and std::invalid_argument is the typed marker
// for arguments that failed to decode ("invalid tool arguments: ...").

#include <autogui/error.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cppautogui::native::parity {

// Stable code, human message, recovery hint and retryability of one error.
struct ToolError {
    std::string code;
    std::string message;
    std::string hint{}; // empty when there is none
    bool retryable{false};

    // The message, then ". Hint: ..." when there is a hint.
    [[nodiscard]] std::string text() const;
    // {"code","message","hint" (null when empty),"retryable"}.
    [[nodiscard]] nlohmann::json structured() const;
    // The complete tools/call result with isError true.
    [[nodiscard]] nlohmann::json to_result() const;
};

// Classifies a caught exception (autogui::Error, std::invalid_argument,
// any other std::exception or a non-standard exception).
[[nodiscard]] ToolError report(const std::exception_ptr& error);
// report(error).text()
[[nodiscard]] std::string describe(const std::exception_ptr& error);
// report(error).to_result()
[[nodiscard]] nlohmann::json error_result(const std::exception_ptr& error);

// Rust Display text of an autogui::Error ("invalid argument: x", ...).
[[nodiscard]] std::string error_message(const autogui::Error& error);

// Throws std::invalid_argument("invalid tool arguments: <detail>").
[[noreturn]] void invalid_arguments(std::string_view detail);

// The error a cancellation check raises once the client cancelled.
[[nodiscard]] autogui::Error cancelled();

// Serde-like reader for one tool-arguments object. The constructor rejects
// a non-object and any field outside `fields` with the same wording as
// serde ("unknown field `x`, expected one of `a`, `b`"). Getters reject
// missing required fields and wrong types; a null optional field is absent.
// Every failure throws via invalid_arguments().
class Args {
  public:
    Args(const nlohmann::json& value, std::initializer_list<std::string_view> fields,
         std::string_view type_name = "struct");

    [[nodiscard]] const nlohmann::json& value() const noexcept { return value_; }
    // The raw field or nullptr when absent or null.
    [[nodiscard]] const nlohmann::json* raw(std::string_view key) const;
    // The raw field; throws "missing field `key`" when absent.
    [[nodiscard]] const nlohmann::json& required(std::string_view key) const;

    [[nodiscard]] std::int32_t i32(std::string_view key) const;
    [[nodiscard]] std::optional<std::int32_t> opt_i32(std::string_view key) const;
    [[nodiscard]] std::optional<std::uint32_t> opt_u32(std::string_view key) const;
    [[nodiscard]] std::optional<std::uint64_t> opt_u64(std::string_view key) const;
    [[nodiscard]] std::optional<bool> opt_bool(std::string_view key) const;
    [[nodiscard]] std::optional<double> opt_f64(std::string_view key) const;
    [[nodiscard]] std::string string(std::string_view key) const;
    [[nodiscard]] std::optional<std::string> opt_string(std::string_view key) const;

  private:
    const nlohmann::json& value_;
};

// Visit values in serde_json's sorted key order. Validating each field as it
// is seen preserves the precedence between unknown fields and invalid values.
template <class Visitor>
void visit_struct(const nlohmann::json& value, std::initializer_list<std::string_view> fields,
                  std::string_view type, Visitor&& visit_field) {
    if (!value.is_object()) {
        [[maybe_unused]] const Args reject(value, fields, type);
    }
    for (const auto& [key, field] : value.items()) {
        if (std::find(fields.begin(), fields.end(), key) == fields.end()) {
            [[maybe_unused]] const Args reject(value, fields, type);
        }
        visit_field(key, field);
    }
}

// One field of a struct validated by decode_fields().
enum class FieldKind { String, Usize, U32, F64, Strings };
struct FieldSpec {
    std::string_view name;
    FieldKind kind;
    bool required;
};

// serde with deny_unknown_fields: keys in sorted order (unknown field or
// wrong type), then missing required fields. `type` is e.g. "struct Click".
void decode_fields(const nlohmann::json& value, std::string_view type,
                   std::span<const FieldSpec> fields);

// A field decode_fields() validated; nullopt when absent or null.
template <class T>
std::optional<T> decoded(const nlohmann::json& value, std::string_view key) {
    const auto found = value.find(key);
    if (found == value.end() || found->is_null()) {
        return std::nullopt;
    }
    return found->get<T>();
}

// Typed conversions of one JSON value with serde's error wording.
[[nodiscard]] std::int32_t to_i32(const nlohmann::json& value);
[[nodiscard]] std::uint32_t to_u32(const nlohmann::json& value);
[[nodiscard]] std::uint64_t to_u64(const nlohmann::json& value);
[[nodiscard]] bool to_bool(const nlohmann::json& value);
[[nodiscard]] std::string to_string(const nlohmann::json& value);
// The value itself when it is an array ("expected a sequence" otherwise).
const nlohmann::json& to_sequence(const nlohmann::json& value);
// A sequence of strings.
[[nodiscard]] std::vector<std::string> to_strings(const nlohmann::json& value);

} // namespace cppautogui::native::parity
