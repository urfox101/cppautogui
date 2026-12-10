#pragma once
// Held keyboard and mouse input (key_down, key_up, mouse_down, mouse_up,
// release_inputs). The bookkeeping is a plain class driven through injected
// press/release operations so it can be tested without sending input.

#include <autogui/types.hpp>

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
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
    [[nodiscard]] bool holds(autogui::MouseButton button) const noexcept;

    [[nodiscard]] bool empty() const noexcept { return keys_.empty() && buttons_.empty(); }
    [[nodiscard]] const std::vector<std::string>& keys() const noexcept { return keys_; }
    [[nodiscard]] std::vector<std::string> button_names() const;
    // {"held_keys": [...], "held_buttons": [...]}
    [[nodiscard]] nlohmann::json held_json() const;

  private:
    std::vector<std::string> keys_;
    std::vector<autogui::MouseButton> buttons_;
};

// The holds of one connection behind their own mutex, shared by the stdio
// thread and the stop watcher (VisualSession). It is owned by the Session
// but never stored in Session::modules(), which is not thread-safe.
// Lock order: ledger mutex, then the input backend's mutex; the backend never
// takes the ledger mutex.
class HeldInputLedger {
  public:
    // Runs fn(HeldInputs&) under the ledger mutex. Every check, press and
    // release of a hold goes through here.
    template <class F> decltype(auto) with(F&& fn) {
        const std::lock_guard<std::mutex> lock(mutex_);
        return std::forward<F>(fn)(held_);
    }

    // Native releases need the backend result before removing a hold.
    template <class F> decltype(auto) with_release_ops(const InputOps& fallback, F&& fn) {
        const std::lock_guard<std::mutex> lock(mutex_);
        return std::forward<F>(fn)(held_, release_ops_ ? *release_ops_ : fallback);
    }

    // These operations also run on the watcher. They must not touch state the
    // stdio thread uses unsynchronized (e.g. AutoGui settings).
    void set_release_ops(InputOps ops);

    // Releases every hold with the release operations set above, or
    // `fallback` when none are set. Failed releases stay recorded. Never
    // throws; a second call with nothing held does nothing.
    HeldInputs::Released release_all(const InputOps& fallback) noexcept;

    // Held buttons indexed by autogui::MouseButton.
    [[nodiscard]] std::array<bool, 3> button_mask() noexcept;

  private:
    std::mutex mutex_;
    HeldInputs held_;
    std::optional<InputOps> release_ops_;
};

} // namespace cppautogui::native::parity::cua_input
