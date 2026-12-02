#pragma once
// Keyboard tools: type_text and hotkey. Port of rsautogui
// crates/control/src/mcp/keyboard.rs and the text batching of mcp/input.rs
// (commit 3e52013). The pure helpers below are exposed so they can be tested
// with fake sinks; none of them touches the desktop.

#include "session.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cppautogui::native::parity {

// type_text and hotkey (Rust mcp/keyboard.rs call).
ToolResult call_keyboard(Session&, const std::string& name, const json& args, const Check&);

namespace keyboard {

inline constexpr std::size_t kMaxTextChars = 4096;
inline constexpr std::size_t kMaxKeys = 8;
inline constexpr std::size_t kMaxKeyBytes = 32;
inline constexpr std::uint32_t kMaxPresses = 50;

// The emergency stop chord (Ctrl+Alt+F12 incl. aliases ctrl/ctrlleft/
// ctrlright/control, alt/altleft/altright/option, f12), compared after a
// Unicode trim and ASCII lower-casing, exactly like Rust is_stop_chord.
[[nodiscard]] bool is_stop_chord(const std::vector<std::string>& keys);

// Rust validate_keys: rejects the stop chord ("ctrl+alt+f12 is reserved for
// the emergency stop and is never sent") and unknown key names ("unknown
// key"), both InvalidArgument, without sending anything.
void validate_keys(const std::vector<std::string>& keys);

// 1..8 keys of 1..32 bytes (InvalidArgument "use 1..8 canonical keys, e.g.
// ctrl,a or enter"), presses 1..50 (default 1; "presses must be 1..50"),
// then validate_keys. Returns the effective press count.
[[nodiscard]] std::uint32_t validate_hotkey(const std::vector<std::string>& keys,
                                            const std::optional<std::uint32_t>& presses);

// Number of Unicode scalar values; throws InvalidArgument "text exceeds 4096
// characters; send smaller chunks" above the limit.
[[nodiscard]] std::size_t checked_text_length(std::string_view text);

// Rust type_text loop: for every batch of at most 32 characters runs
// check(), then focus(), then send(batch). The first exception stops it.
void type_batches(std::string_view text, const std::function<void()>& check,
                  const std::function<void()>& focus,
                  const std::function<void(std::string_view)>& send);

// Rust hotkey loop: `presses` times focus(), check(), send().
void press_chords(std::uint32_t presses, const std::function<void()>& focus,
                  const std::function<void()>& check, const std::function<void()>& send);

} // namespace keyboard
} // namespace cppautogui::native::parity
