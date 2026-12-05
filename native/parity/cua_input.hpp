#pragma once
// Held keyboard and mouse input (key_down, key_up, mouse_down, mouse_up,
// release_inputs). The bookkeeping is a plain class driven through injected
// press/release operations so it can be tested without sending input.

#include <autogui/types.hpp>

#include <nlohmann/json.hpp>

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace cppautogui::native::parity::cua_input {

inline constexpr std::size_t kMaxHeldKeys = 8;
inline constexpr std::size_t kMaxKeyBytes = 32;

// The input operations HeldInputs drives. Release operations may throw; a
// throwing release leaves the input recorded as held.
struct InputOps {
    std::function<void(const std::string& key)> press_key;
    std::function<void(const std::string& key)> release_key;
    std::function<void(autogui::MouseButton)> press_button;
    std::function<void(autogui::MouseButton)> release_button;
};

// The keys and buttons one connection holds, in press order.
class HeldInputs {
  public:
    // The canonical name of `key` when it may be pressed now. InvalidArgument
    // for an unknown name, a key already held, more than 8 held keys, or a
    // key that would complete the Ctrl+Alt+F12 stop chord.
    [[nodiscard]] std::string check_hold(std::string_view key) const;
    // The canonical name of `key` when this connection holds it.
    [[nodiscard]] std::string check_release(std::string_view key) const;
    // InvalidArgument when `button` is already held / not held.
    void check_press(autogui::MouseButton button) const;
    void check_unpress(autogui::MouseButton button) const;

    // Presses, then records. When the press throws, the input is released
    // (best effort, it may have been sent) and the error propagates.
    void press_key(const std::string& canonical, const InputOps& ops);
    void press_button(autogui::MouseButton button, const InputOps& ops);
    // Releases, then forgets. A throwing release keeps the input recorded.
    void release_key(const std::string& canonical, const InputOps& ops);
    void release_button(autogui::MouseButton button, const InputOps& ops);

    struct Released {
        std::vector<std::string> keys;
        std::vector<std::string> buttons;
    };
    // Releases buttons first (ending a drag with its modifiers still down),
    // then keys in reverse press order. Inputs whose release throws stay
    // recorded; never throws.
    Released release_all(const InputOps& ops) noexcept;
    // Forgets every held button without sending input, for when the server
    // has already released all mouse buttons after a failed call.
    void forget_buttons() noexcept { buttons_.clear(); }

    [[nodiscard]] bool empty() const noexcept { return keys_.empty() && buttons_.empty(); }
    [[nodiscard]] const std::vector<std::string>& keys() const noexcept { return keys_; }
    [[nodiscard]] std::vector<std::string> button_names() const;
    // {"held_keys": [...], "held_buttons": [...]}
    [[nodiscard]] nlohmann::json held_json() const;

  private:
    std::vector<std::string> keys_;
    std::vector<autogui::MouseButton> buttons_;
};

} // namespace cppautogui::native::parity::cua_input
