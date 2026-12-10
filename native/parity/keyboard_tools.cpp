// Keyboard tools: type_text and hotkey. Port of rsautogui
// crates/control/src/mcp/keyboard.rs (commit 3e52013).

#include "keyboard_tools.hpp"

#include "capture_tools.hpp"
#include "errors.hpp"
#include "pointer_tools.hpp"
#include "util.hpp"
#include "win32.hpp"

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

} // namespace

bool is_stop_chord(const std::vector<std::string>& keys) {
    const auto has = [&](std::initializer_list<std::string_view> names) {
        return std::any_of(keys.begin(), keys.end(), [&](const std::string& key) {
            const std::string lowered = ascii_lower(win32::trim(key));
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
    const std::size_t count = count_chars(text);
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

using K = FieldKind;
constexpr std::array<FieldSpec, 2> kTypeTextFields{{{"target", K::String, true},
                                                    {"text", K::String, true}}};
constexpr std::array<FieldSpec, 3> kHotkeyFields{{{"target", K::String, true},
                                                  {"keys", K::Strings, true},
                                                  {"presses", K::U32, false}}};

ToolResult type_text(Session& session, const json& args, const Check& check) {
    // Unknown fields first, then types in sorted key order, then missing.
    [[maybe_unused]] const Args a(args, {"target", "text"}, "struct TypeText");
    decode_fields(args, "struct TypeText", kTypeTextFields);
    const auto text = args.at("text").get<std::string>();
    const std::size_t count = keyboard::checked_text_length(text);
    const autogui::Window window = session.target(args.at("target").get<std::string>());
    session.activate(window, check);
    keyboard::type_batches(
        text, check, [&] { active(window); },
        [&](std::string_view chunk) { session.gui().write(chunk); });
    return ToolResult{json{{"characters_sent", count},
                           {"note", "input sent; capture/inspect the app to confirm its result"}}};
}

ToolResult hotkey(Session& session, const json& args, const Check& check) {
    [[maybe_unused]] const Args a(args, {"target", "keys", "presses"}, "struct Hotkey");
    decode_fields(args, "struct Hotkey", kHotkeyFields);
    const auto keys = args.at("keys").get<std::vector<std::string>>();
    // Key names and the press count are validated before any focus change.
    const std::uint32_t count =
        keyboard::validate_hotkey(keys, decoded<std::uint32_t>(args, "presses"));
    const autogui::Window window = session.target(args.at("target").get<std::string>());
    session.activate(window, check);
    std::vector<std::string_view> views(keys.begin(), keys.end());
    keyboard::press_chords(
        count, [&] { active(window); }, check, [&] { session.gui().hotkey(views); });
    return ToolResult{json{{"keys_sent", keys}, {"presses", count}}};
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
