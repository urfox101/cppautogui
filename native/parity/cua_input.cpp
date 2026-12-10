// Held keyboard and mouse input: key_down, key_up, mouse_down, mouse_up and
// release_inputs. Every held input is recorded per connection and released by
// key_up/mouse_up, release_inputs, the stop chord (cua_around_call) and the
// end of the connection (~Session).
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "cua_input.hpp"

#include "capture_tools.hpp"
#include "cua_tools.hpp"
#include "errors.hpp"
#include "keyboard_tools.hpp"
#include "module_state.hpp"
#include "pointer_tools.hpp"

#include <autogui/dpi.hpp>
#include <autogui/error.hpp>
#include <autogui/gui.hpp>
#include <autogui/keys.hpp>

#include <algorithm>
#include <utility>

namespace cppautogui::native::parity {
namespace cua_input {
namespace {

using autogui::Error;
using autogui::ErrorCode;
using autogui::MouseButton;

std::string canonical_key(std::string_view key) {
    if (key.empty() || key.size() > kMaxKeyBytes) {
        throw Error(ErrorCode::InvalidArgument, "key must be 1..32 bytes, e.g. shift, ctrl or a");
    }
    auto canonical = autogui::keys::normalize(key);
    if (!canonical) {
        throw Error(ErrorCode::InvalidArgument, "unknown key; use a key name accepted by hotkey");
    }
    return std::move(*canonical);
}

// Presses, and on any error (the SDK reports the stop chord or fail-safe
// after sending) releases before rethrowing the original error.
template <class Press, class Release> void press_or_undo(Press press, Release release) {
    try {
        press();
    } catch (...) {
        try {
            release();
        } catch (...) {
            // The original error is the one to report.
        }
        throw;
    }
}

} // namespace

std::string HeldInputs::check_hold(std::string_view key) const {
    auto canonical = canonical_key(key);
    if (std::find(keys_.begin(), keys_.end(), canonical) != keys_.end()) {
        throw Error(ErrorCode::InvalidArgument, "key is already held; call key_up first");
    }
    if (keys_.size() >= kMaxHeldKeys) {
        throw Error(ErrorCode::InvalidArgument,
                    "at most 8 keys can be held; call key_up or release_inputs first");
    }
    auto chord = keys_;
    chord.push_back(canonical);
    if (keyboard::is_stop_chord(chord)) {
        throw Error(ErrorCode::InvalidArgument,
                    "ctrl+alt+f12 is reserved for the emergency stop and is never sent");
    }
    return canonical;
}

std::string HeldInputs::check_release(std::string_view key) const {
    auto canonical = canonical_key(key);
    if (std::find(keys_.begin(), keys_.end(), canonical) == keys_.end()) {
        throw Error(ErrorCode::InvalidArgument,
                    "key is not held by this connection; only keys pressed by key_down can be "
                    "released");
    }
    return canonical;
}

void HeldInputs::check_press(MouseButton button) const {
    if (std::find(buttons_.begin(), buttons_.end(), button) != buttons_.end()) {
        throw Error(ErrorCode::InvalidArgument, "button is already held; call mouse_up first");
    }
}

void HeldInputs::check_unpress(MouseButton button) const {
    if (std::find(buttons_.begin(), buttons_.end(), button) == buttons_.end()) {
        throw Error(ErrorCode::InvalidArgument,
                    "button is not held by this connection; only buttons pressed by mouse_down "
                    "can be released");
    }
}

void HeldInputs::press_key(const std::string& canonical, const InputOps& ops) {
    // Allocate the key and its ledger slot before sending input.
    std::string held_key = canonical;
    keys_.reserve(kMaxHeldKeys);
    press_or_undo([&] { ops.press_key(held_key); }, [&] { ops.release_key(held_key); });
    keys_.push_back(std::move(held_key));
}

void HeldInputs::press_button(MouseButton button, const InputOps& ops) {
    buttons_.reserve(3);
    press_or_undo([&] { ops.press_button(button); }, [&] { ops.release_button(button); });
    buttons_.push_back(button);
}

void HeldInputs::release_key(const std::string& canonical, const InputOps& ops) {
    ops.release_key(canonical);
    std::erase(keys_, canonical);
}

bool HeldInputs::holds(MouseButton button) const noexcept {
    return std::find(buttons_.begin(), buttons_.end(), button) != buttons_.end();
}

void HeldInputs::release_button(MouseButton button, const InputOps& ops) {
    ops.release_button(button);
    std::erase(buttons_, button);
}

HeldInputs::Released HeldInputs::release_all(const InputOps& ops) noexcept {
    Released released;
    try {
        for (const auto button : std::vector<MouseButton>(buttons_)) {
            try {
                release_button(button, ops);
                released.buttons.emplace_back(button_name(button));
            } catch (...) {
                // Stays recorded; the next release attempt retries it.
            }
        }
        const std::vector<std::string> keys(keys_.rbegin(), keys_.rend());
        for (const auto& key : keys) {
            try {
                release_key(key, ops);
                released.keys.push_back(key);
            } catch (...) {
                // Stays recorded; the next release attempt retries it.
            }
        }
    } catch (...) {
        // Allocation failure: whatever is still recorded stays held.
    }
    return released;
}

std::vector<std::string> HeldInputs::button_names() const {
    std::vector<std::string> names;
    for (const auto button : buttons_) {
        names.emplace_back(button_name(button));
    }
    return names;
}

nlohmann::json HeldInputs::held_json() const {
    return nlohmann::json{{"held_keys", keys_}, {"held_buttons", button_names()}};
}

void HeldInputLedger::set_release_ops(InputOps ops) {
    const std::lock_guard<std::mutex> lock(mutex_);
    release_ops_ = std::move(ops);
}

HeldInputs::Released HeldInputLedger::release_all(const InputOps& fallback) noexcept {
    return with_release_ops(fallback, [](HeldInputs& held, const InputOps& ops) {
        return held.release_all(ops);
    });
}

std::array<bool, 3> HeldInputLedger::button_mask() noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::array<bool, 3> mask{};
    for (const auto button : {MouseButton::Left, MouseButton::Right, MouseButton::Middle}) {
        mask[static_cast<std::size_t>(button)] = held_.holds(button);
    }
    return mask;
}

} // namespace cua_input

namespace {

using autogui::Error;
using autogui::ErrorCode;
using autogui::MouseButton;
using cua_input::HeldInputs;
using cua_input::InputOps;

using cua_input::HeldInputLedger;

// A new hold is refused once the stop chord latched. Checked under the
// ledger mutex, so the stop watcher either sees the hold or it never starts.
void refuse_after_stop(const Session& session) {
    if (session.stopped()) {
        throw Error(ErrorCode::Stopped, "stopped by emergency stop chord (Ctrl+Alt+F12)");
    }
}

// Releases a button with SendInput, bypassing the SDK's stop/fail-safe gate.
void send_button_up(MouseButton button) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    switch (button) {
    case MouseButton::Right:
        input.mi.dwFlags = MOUSEEVENTF_RIGHTUP;
        break;
    case MouseButton::Middle:
        input.mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
        break;
    case MouseButton::Left:
        input.mi.dwFlags = MOUSEEVENTF_LEFTUP;
        break;
    }
    if (SendInput(1, &input, sizeof(INPUT)) != 1) {
        throw Error(ErrorCode::Input, "could not release the mouse button");
    }
}

InputOps session_ops(Session& session) {
    autogui::AutoGui& gui = session.gui();
    InputOps ops;
    ops.press_key = [&gui](const std::string& key) { gui.key_down(key); };
    // KeyHold releases unconditionally, even after the stop chord.
    ops.release_key = [&gui](const std::string& key) {
        const autogui::KeyHold release(gui, std::vector<std::string>{key});
    };
    ops.press_button = [&gui](MouseButton button) {
        const autogui::DpiGuard dpi;
        gui.mouse_down(button);
    };
    ops.release_button = [&gui](MouseButton button) {
        try {
            const autogui::DpiGuard dpi;
            gui.mouse_up(button);
        } catch (const Error& e) {
            // The SDK sends the release before it reports the stop chord.
            if (e.code() != ErrorCode::Stopped) {
                send_button_up(button);
            }
        }
    };
    return ops;
}

// mouse_down / mouse_up arguments: a button and an optional pointer_move.
struct ButtonCall {
    MouseButton button{MouseButton::Left};
    std::optional<json> move{}; // pointer_move arguments when moving first
};

ButtonCall button_call(const json& args) {
    const Args a(args, {"button", "capture_id", "display", "target", "x", "y"},
                 "struct MouseButtonInput");
    ButtonCall call;
    call.button = parse_button(a.opt_string("button"));
    const auto capture_id = a.opt_string("capture_id");
    const auto target = a.opt_string("target");
    const auto display = a.opt_string("display");
    const auto x = a.opt_i32("x");
    const auto y = a.opt_i32("y");
    const bool any = capture_id || target || display || x || y;
    if (!any) {
        return call;
    }
    if (!capture_id || !x || !y || target.has_value() == display.has_value()) {
        throw Error(ErrorCode::InvalidArgument,
                    "to move first give capture_id, x, y and exactly one of target or display; "
                    "otherwise give none of them");
    }
    json move{{"capture_id", *capture_id}, {"x", *x}, {"y", *y}};
    if (target) {
        move["target"] = *target;
    } else {
        move["display"] = *display;
    }
    call.move = std::move(move);
    return call;
}

// Moves like pointer_move (consuming the proof) or, without coordinates,
// drops the proof: a button press changes what the capture showed.
json move_first(Session& session, const ButtonCall& call, const Check& check) {
    if (!call.move) {
        session.capture.reset();
        return json::object();
    }
    const auto moved = call_pointer(session, "pointer_move", *call.move, check);
    return json{{"x", moved.data.at("x")}, {"y", moved.data.at("y")}};
}

json with_held(json detail, const HeldInputs& held) {
    detail.update(held.held_json());
    return detail;
}

ToolResult key_down(Session& session, const json& args, const Check& check) {
    const Args a(args, {"key", "target"}, "struct KeyDown");
    const auto key = a.string("key");
    const auto target = a.string("target");
    auto& ledger = session.held_inputs();
    const auto canonical = ledger.with([&](HeldInputs& held) { return held.check_hold(key); });
    const autogui::Window window = session.target(target);
    // The shared activation path gets past the foreground lock, as for
    // hotkey and type_text; Window::activate alone can be refused.
    session.activate(window, check);
    check();
    active(window);
    return ToolResult{ledger.with([&](HeldInputs& held) {
        // Checked again: the stop watcher may have run since validation.
        (void)held.check_hold(canonical);
        refuse_after_stop(session);
        held.press_key(canonical, session_ops(session));
        return with_held(json{{"key", canonical},
                              {"pressed", true},
                              {"note", "key held; release it with key_up or release_inputs"}},
                         held);
    })};
}

ToolResult key_up(Session& session, const json& args) {
    const Args a(args, {"key"}, "struct KeyUp");
    const auto key = a.string("key");
    return ToolResult{session.held_inputs().with_release_ops(
        session_ops(session), [&](HeldInputs& held, const InputOps& ops) {
            const auto canonical = held.check_release(key);
            held.release_key(canonical, ops);
            return with_held(json{{"key", canonical}, {"released", true}}, held);
        })};
}

ToolResult mouse_button(Session& session, bool down, const json& args, const Check& check) {
    const auto call = button_call(args);
    auto& ledger = session.held_inputs();
    const auto validate = [&](const HeldInputs& held) {
        if (down) {
            held.check_press(call.button);
        } else {
            held.check_unpress(call.button);
        }
    };
    ledger.with(validate);
    json detail = move_first(session, call, check);
    detail["button"] = button_name(call.button);
    if (down) {
        check();
    }
    return ToolResult{ledger.with([&](HeldInputs& held) {
        validate(held);
        if (down) {
            refuse_after_stop(session);
            held.press_button(call.button, session_ops(session));
            detail["pressed"] = true;
            detail["note"] = "button held; release it with mouse_up or release_inputs";
        } else {
            held.release_button(call.button, session_ops(session));
            detail["released"] = true;
        }
        return with_held(std::move(detail), held);
    })};
}

ToolResult release_inputs(Session& session, const json& args) {
    const Args a(args, {}, "struct Empty");
    return ToolResult{session.held_inputs().with_release_ops(
        session_ops(session), [](HeldInputs& held, const InputOps& ops) {
            const auto released = held.release_all(ops);
            if (!held.empty()) {
                throw Error(ErrorCode::Input,
                            "some held inputs could not be released; call release_inputs again");
            }
            return with_held(
                json{{"released_keys", released.keys}, {"released_buttons", released.buttons}}, held);
        })};
}

} // namespace

ToolResult call_cua_input(Session& session, const std::string& name, const json& args,
                          const Check& check_in) {
    const Check check = check_in ? check_in : Check([] {});
    if (name == "key_down") {
        return key_down(session, args, check);
    }
    if (name == "key_up") {
        return key_up(session, args);
    }
    if (name == "mouse_down" || name == "mouse_up") {
        return mouse_button(session, name == "mouse_down", args, check);
    }
    if (name == "release_inputs") {
        return release_inputs(session, args);
    }
    throw Error(ErrorCode::InvalidArgument, "unknown tool");
}

std::array<bool, 3> cua_held_button_mask(Session& session) noexcept {
    return session.held_inputs().button_mask();
}

void cua_release_held_inputs(Session& session) noexcept {
    try {
        // Only the ledger and a reference to the GUI are touched here, so the
        // stop watcher may call this while the stdio thread runs a tool.
        (void)session.held_inputs().release_all(session_ops(session));
    } catch (...) {
        // Called from ~Session and the stop paths; nothing can be reported.
    }
}

void cua_set_release_backend(Session& session, autogui::Backend& backend) {
    InputOps ops;
    ops.release_key = [&backend](const std::string& key) { backend.key(key, false); };
    ops.release_button = [&backend](MouseButton button) { backend.button(button, false); };
    session.held_inputs().set_release_ops(std::move(ops));
}

} // namespace cppautogui::native::parity
