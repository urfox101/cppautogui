#pragma once
// Pure, separately testable parts of the paste_text tool. Port of rsautogui
// crates/control/src/mcp/paste.rs and AutoGui::paste (src/clipboard.rs).
// `call_paste` itself is declared in session.hpp.

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace cppautogui::native::parity {

// Longest text accepted by paste_text, in Unicode scalar values.
inline constexpr std::size_t kMaxPasteChars = 20'000;
// Time allowed for the target to read the clipboard after Ctrl+V.
inline constexpr std::chrono::milliseconds kPasteSettle{150};

struct PasteArgs {
    std::string target;
    std::string text;
    std::optional<bool> restore_clipboard;
};

// Rejects unknown fields and wrong types like serde (deny_unknown_fields).
[[nodiscard]] PasteArgs parse_paste_args(const nlohmann::json& arguments);

// Number of Unicode scalar values in UTF-8 `text` (Rust `chars().count()`).
[[nodiscard]] std::size_t count_chars(std::string_view text) noexcept;

// Validates the text limits before anything touches the session or the
// clipboard: more than 20000 characters, or a NUL. Returns the char count.
[[nodiscard]] std::size_t validate_paste_text(std::string_view text);

// Explains why the previous clipboard was not put back. Only meaningful when
// the clipboard was not restored.
[[nodiscard]] std::string_view not_restored_note(bool restore, bool had_text) noexcept;

// The `note` of the result object.
[[nodiscard]] std::string paste_note(bool restored, bool restore, bool had_text);

// Clipboard access, replaceable in tests.
struct ClipboardOps {
    std::function<std::optional<std::string>()> get_text;
    std::function<void(std::string_view)> set_text;
};

// The SDK clipboard (autogui::clipboard).
[[nodiscard]] ClipboardOps system_clipboard();

// Steps of AutoGui::paste that need the desktop.
struct PasteSteps {
    std::function<void()> before_action;       // stop latch / fail-safe check
    std::function<void()> send_paste_chord;    // Ctrl+V
    std::function<void()> settle;              // wait kPasteSettle
    std::function<void()> after_write;         // fail-safe check, errors ignored
    std::function<void()> before_clipboard;    // recheck after reading the prior value
};

// AutoGui::paste: puts `text` on the clipboard, sends the chord, then puts
// the previous text back when `restore` and the clipboard held text. Errors
// before the chord mean nothing was pasted; from the chord on, errors from
// the restore and the final safety check are swallowed and a chord error is
// rethrown only after the restore ran. Returns whether the previous text was
// restored.
[[nodiscard]] bool paste_through_clipboard(std::string_view text, bool restore,
                                           const ClipboardOps& clipboard, const PasteSteps& steps);

// The result object of mcp/paste.rs.
[[nodiscard]] nlohmann::json paste_result(std::size_t characters, bool restored, bool restore,
                                          bool had_text);

} // namespace cppautogui::native::parity
