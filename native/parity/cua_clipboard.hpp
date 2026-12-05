#pragma once
// clipboard_read / clipboard_write helpers. Clipboard text never appears in
// an error message or log line.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace cppautogui::native::parity::cua_clipboard {

// Longest text clipboard_write accepts and clipboard_read returns, in
// Unicode scalar values.
inline constexpr std::size_t kMaxClipboardChars = 100'000;

// Number of Unicode scalar values in UTF-8 `text`.
[[nodiscard]] std::size_t count_chars(std::string_view text) noexcept;

// The text clipboard_write accepts: at most 100000 characters, no NUL, valid
// UTF-8. Returns the character count; InvalidArgument otherwise.
[[nodiscard]] std::size_t validate_text(std::string_view text);

// What the clipboard held.
struct Contents {
    enum class Format { Text, Empty, NonText };
    Format format{Format::Empty};
    std::optional<std::string> text{}; // UTF-8, only for Format::Text
};

// clipboard_read's result: {"text","format","length","truncated"}; text is
// cut after kMaxClipboardChars characters.
[[nodiscard]] nlohmann::json read_result(const Contents& contents);

// UTF-16 <-> UTF-8. to_utf16 throws InvalidArgument on invalid UTF-8.
[[nodiscard]] std::wstring to_utf16(std::string_view utf8);
[[nodiscard]] std::string to_utf8(std::wstring_view utf16);

// The Windows clipboard, opened with retries while another program holds it.
[[nodiscard]] Contents read_clipboard();
void write_clipboard(std::string_view utf8);

} // namespace cppautogui::native::parity::cua_clipboard
