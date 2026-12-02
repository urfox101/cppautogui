#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "autogui/backend.hpp"
#include "autogui/settings.hpp"
#include "autogui/stop.hpp"
#include "autogui/tween.hpp"
#include "autogui/types.hpp"

namespace autogui {

class AutoGui;

class KeyHold {
public:
    KeyHold(AutoGui& gui, std::vector<std::string> keys);
    ~KeyHold() noexcept;

    KeyHold(const KeyHold&) = delete;
    KeyHold& operator=(const KeyHold&) = delete;

private:
    AutoGui* gui_{nullptr};
    std::vector<std::string> keys_{};
};

class AutoGui {
public:
    AutoGui();
    explicit AutoGui(std::unique_ptr<Backend> backend);
    AutoGui(std::unique_ptr<Backend> backend, Settings settings);

    [[nodiscard]] const Settings& settings() const noexcept { return settings_; }
    [[nodiscard]] Settings& settings_mut() noexcept { return settings_; }

    [[nodiscard]] Size size() const;
    [[nodiscard]] Point position() const;

    void move_to(std::int32_t x, std::int32_t y,
                 std::chrono::milliseconds duration = std::chrono::milliseconds{0},
                 const Tween& tween = tweens::linear);
    void move_rel(std::int32_t dx, std::int32_t dy,
                  std::chrono::milliseconds duration = std::chrono::milliseconds{0},
                  const Tween& tween = tweens::linear);
    void click(MouseButton button = MouseButton::Left, std::uint32_t clicks = 1,
               std::chrono::milliseconds interval = std::chrono::milliseconds{0});
    void mouse_down(MouseButton button = MouseButton::Left);
    void mouse_up(MouseButton button = MouseButton::Left);
    void drag_to(std::int32_t x, std::int32_t y,
                 std::chrono::milliseconds duration = std::chrono::milliseconds{0},
                 MouseButton button = MouseButton::Left,
                 const Tween& tween = tweens::linear);
    void scroll(std::int32_t dy, std::int32_t dx = 0);

    void key_down(std::string_view key);
    void key_up(std::string_view key);
    void press(std::string_view key, std::uint32_t presses = 1,
               std::chrono::milliseconds interval = std::chrono::milliseconds{0});
    void hotkey(const std::vector<std::string_view>& keys);
    void write(std::string_view text);
    [[nodiscard]] KeyHold hold(const std::vector<std::string_view>& keys);

    [[nodiscard]] Screenshot screenshot(std::optional<Rect> region = std::nullopt) const;

    void check_safety() const;
    void trip_stop() noexcept { stop_latch_.trip(); }

private:
    friend class KeyHold;
    void after_mutation() const;
    void release_key_unconditional(std::string_view key) noexcept;

    std::unique_ptr<Backend> backend_;
    Settings settings_;
    stop::StopLatch stop_latch_;
};

}  // namespace autogui
