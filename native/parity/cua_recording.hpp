#pragma once
// Trajectory recording (start_recording, stop_recording, recording_status).
// While a recording runs, every tool call of the session appends one JSON
// line to <directory>/trajectory.jsonl. The pure formatting and redaction
// helpers are exposed for tests.

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cppautogui::native::parity::cua_recording {

// Strings longer than this many bytes and arrays longer than this many items
// are trimmed in recorded results.
inline constexpr std::size_t kMaxRecordedStringBytes = 2048;
inline constexpr std::size_t kMaxRecordedItems = 200;

// The catalog recorded arguments are redacted against (with
// redact_tool_arguments, the action log's policy): the 27 rsautogui tools
// and the extension tools.
[[nodiscard]] const nlohmann::json& recording_catalog();

// structuredContent with clipboard_read's text replaced by "[n chars]" and large strings
// and arrays trimmed (trim_large).
[[nodiscard]] nlohmann::json redact_result(std::string_view tool, const nlohmann::json& data);

// Long strings become a UTF-8-safe prefix plus "...[trimmed N bytes]"; long
// arrays keep their first items plus {"trimmed_items": N}.
[[nodiscard]] nlohmann::json trim_large(const nlohmann::json& value);

// "2026-12-06T10:20:30.123Z"
[[nodiscard]] std::string iso8601_utc(std::chrono::system_clock::time_point time);
// "20261206T102030Z" (default folder name)
[[nodiscard]] std::string folder_stamp(std::chrono::system_clock::time_point time);

// Standard base64 (with or without padding); std::nullopt when malformed.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> decode_base64(std::string_view text);

// One recorded call, before redaction.
struct Entry {
    std::uint64_t seq{0};
    std::string tool;
    std::size_t depth{0}; // 0 for a top-level call, 1 for a run step
    std::chrono::system_clock::time_point started{};
    std::chrono::milliseconds duration{0};
    bool ok{true};
    std::optional<std::string> error_code{};
    std::optional<std::string> error_message{};
    nlohmann::json arguments;
    nlohmann::json result; // structuredContent, null when the call threw
    std::optional<std::string> image{};
};

// The JSON object written as one trajectory line: arguments redacted with
// redact_tool_arguments(recording_catalog(), fallback), result with
// redact_result.
[[nodiscard]] nlohmann::json trajectory_line(const Entry& entry,
                                             const nlohmann::json* fallback = nullptr);
// trajectory_line serialized on one line, ending in '\n'.
[[nodiscard]] std::string trajectory_text(const Entry& entry,
                                          const nlohmann::json* fallback = nullptr);

} // namespace cppautogui::native::parity::cua_recording
