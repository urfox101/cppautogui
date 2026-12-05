// Keyboard tools: type_text and hotkey. Port of rsautogui
// crates/control/src/mcp/keyboard.rs (commit 3e52013).

#include "keyboard_tools.hpp"

#include "capture_tools.hpp"
#include "errors.hpp"
#include "pointer_tools.hpp"

#include <autogui/error.hpp>
#include <autogui/keys.hpp>

#include <algorithm>
#include <array>
#include <string_view>

namespace cppautogui::native::parity {

namespace keyboard {
namespace {

using autogui::Error;
using autogui::ErrorCode;

// Length in bytes of the Unicode White_Space character at the start of
// `text`, or 0 when it does not start with one (Rust char::is_whitespace).
std::size_t space_at(std::string_view text) {
    if (text.empty()) {
        return 0;
    }
    const auto b0 = static_cast<unsigned char>(text[0]);
    if (b0 == 0x20 || (b0 >= 0x09 && b0 <= 0x0D)) {
        return 1;
    }
    if (b0 < 0xC2 || text.size() < 2) {
        return 0;
    }
    const auto b1 = static_cast<unsigned char>(text[1]);
    if (b0 == 0xC2) {
        return b1 == 0x85 || b1 == 0xA0 ? 2 : 0; // U+0085, U+00A0
    }
    if (text.size() < 3) {
        return 0;
    }
    const auto b2 = static_cast<unsigned char>(text[2]);
    if (b0 == 0xE1 && b1 == 0x9A && b2 == 0x80) {
        return 3; // U+1680
    }
    if (b0 == 0xE2 && b1 == 0x80 &&
        ((b2 >= 0x80 && b2 <= 0x8A) || b2 == 0xA8 || b2 == 0xA9 || b2 == 0xAF)) {
        return 3; // U+2000..200A, U+2028, U+2029, U+202F
    }
    if (b0 == 0xE2 && b1 == 0x81 && b2 == 0x9F) {
        return 3; // U+205F
    }
    if (b0 == 0xE3 && b1 == 0x80 && b2 == 0x80) {
        return 3; // U+3000
    }
    return 0;
}

// Rust str::trim.
std::string_view trim(std::string_view text) {
    while (const std::size_t n = space_at(text)) {
        text.remove_prefix(n);
    }
    while (!text.empty()) {
        // Try the 1, 2 and 3 byte suffixes that can be whitespace.
        std::size_t cut = 0;
        for (std::size_t len = 1; len <= std::min<std::size_t>(3, text.size()); ++len) {
            const auto tail = text.substr(text.size() - len);
            if (space_at(tail) == len) {
                cut = len;
                break;
            }
        }
        if (cut == 0) {
            break;
        }
        text.remove_suffix(cut);
    }
    return text;
}

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

} // namespace

bool is_stop_chord(const std::vector<std::string>& keys) {
    const auto has = [&](std::initializer_list<std::string_view> names) {
        return std::any_of(keys.begin(), keys.end(), [&](const std::string& key) {
            const std::string lowered = ascii_lower(trim(key));
            return std::find(names.begin(), names.end(), std::string_view(lowered)) !=
                   names.end();
        });
    };
    return has({"ctrl", "ctrlleft", "ctrlright", "control"}) &&
           has({"alt", "altleft", "altright", "option"}) && has({"f12"});
}

void validate_keys(const std::vector<std::string>& keys) {
    if (is_stop_chord(keys)) {
        throw Error(ErrorCode::InvalidArgument,
                    "ctrl+alt+f12 is reserved for the emergency stop and is never sent");
    }
    // The SDK's normalization is the Rust keys::normalize table (checked by
    // keyboard_test), so no backend is needed to reject unknown names.
    for (const std::string& key : keys) {
        if (!autogui::keys::normalize(key)) {
            throw Error(ErrorCode::InvalidArgument, "unknown key");
        }
    }
}

std::uint32_t validate_hotkey(const std::vector<std::string>& keys,
                              const std::optional<std::uint32_t>& presses) {
    if (keys.empty() || keys.size() > kMaxKeys ||
        std::any_of(keys.begin(), keys.end(),
                    [](const std::string& k) { return k.empty() || k.size() > kMaxKeyBytes; })) {
        throw Error(ErrorCode::InvalidArgument, "use 1..8 canonical keys, e.g. ctrl,a or enter");
    }
    const std::uint32_t count = presses.value_or(1);
    if (count < 1 || count > kMaxPresses) {
        throw Error(ErrorCode::InvalidArgument, "presses must be 1..50");
    }
    validate_keys(keys);
    return count;
}

std::size_t checked_text_length(std::string_view text) {
    std::size_t count = 0;
    for (const char c : text) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) {
            ++count;
        }
    }
    if (count > kMaxTextChars) {
        throw Error(ErrorCode::InvalidArgument,
                    "text exceeds 4096 characters; send smaller chunks");
    }
    return count;
}

void type_batches(std::string_view text, const std::function<void()>& check,
                  const std::function<void()>& focus,
                  const std::function<void(std::string_view)>& send) {
    type_chunks(text, [&](std::string_view chunk) {
        check();
        focus();
        send(chunk);
    });
}

void press_chords(std::uint32_t presses, const std::function<void()>& focus,
                  const std::function<void()>& check, const std::function<void()>& send) {
    for (std::uint32_t i = 0; i < presses; ++i) {
        focus();
        check();
        send();
    }
}

} // namespace keyboard

namespace {

using autogui::Error;
using autogui::ErrorCode;

const json* present(const json& args, std::string_view key) {
    const auto it = args.find(key);
    return it == args.end() ? nullptr : &*it;
}

ToolResult type_text(Session& session, const json& args, const Check& check) {
    [[maybe_unused]] const Args a(args, {"target", "text"}, "struct TypeText");
    // serde visits keys in sorted order: target, then text; then missing.
    std::optional<std::string> target;
    std::optional<std::string> text;
    if (const json* v = present(args, "target")) {
        target = to_string(*v);
    }
    if (const json* v = present(args, "text")) {
        text = to_string(*v);
    }
    if (!target) {
        invalid_arguments("missing field `target`");
    }
    if (!text) {
        invalid_arguments("missing field `text`");
    }
    const std::size_t count = keyboard::checked_text_length(*text);
    const autogui::Window window = session.target(*target);
    session.activate(window, check);
    keyboard::type_batches(
        *text, check, [&] { active(window); },
        [&](std::string_view chunk) { session.gui().write(chunk); });
    return ToolResult{json{{"characters_sent", count},
                           {"note", "input sent; capture/inspect the app to confirm its result"}}};
}

ToolResult hotkey(Session& session, const json& args, const Check& check) {
    [[maybe_unused]] const Args a(args, {"target", "keys", "presses"}, "struct Hotkey");
    // serde visits keys in sorted order: keys, presses, target; then missing.
    std::optional<std::vector<std::string>> keys;
    std::optional<std::uint32_t> presses;
    std::optional<std::string> target;
    if (const json* v = present(args, "keys")) {
        std::vector<std::string> list;
        for (const json& item : to_sequence(*v)) {
            list.push_back(to_string(item));
        }
        keys = std::move(list);
    }
    if (const json* v = present(args, "presses")) {
        if (!v->is_null()) {
            presses = to_u32(*v);
        }
    }
    if (const json* v = present(args, "target")) {
        target = to_string(*v);
    }
    if (!target) {
        invalid_arguments("missing field `target`");
    }
    if (!keys) {
        invalid_arguments("missing field `keys`");
    }
    // Key names and the press count are validated before any focus change.
    const std::uint32_t count = keyboard::validate_hotkey(*keys, presses);
    const autogui::Window window = session.target(*target);
    session.activate(window, check);
    std::vector<std::string_view> views(keys->begin(), keys->end());
    keyboard::press_chords(
        count, [&] { active(window); }, check, [&] { session.gui().hotkey(views); });
    return ToolResult{json{{"keys_sent", *keys}, {"presses", count}}};
}

} // namespace

ToolResult call_keyboard(Session& session, const std::string& name, const json& args,
                         const Check& check_in) {
    const Check check = check_in ? check_in : Check([] {});
    if (name == "type_text") {
        return type_text(session, args, check);
    }
    if (name == "hotkey") {
        return hotkey(session, args, check);
    }
    throw Error(ErrorCode::InvalidArgument, "unknown tool");
}

} // namespace cppautogui::native::parity
