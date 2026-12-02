#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "autogui/settings.hpp"
#include "autogui/types.hpp"

namespace autogui {

struct WindowSettings {
    std::chrono::milliseconds pause{100};
    bool failsafe{true};
    bool stop_key{true};
    std::vector<Point> failsafe_points{};

    [[nodiscard]] static WindowSettings from(const Settings& s) {
        return WindowSettings{s.pause, s.failsafe, s.stop_key, s.failsafe_points};
    }
};

class Window {
public:
    Window(std::intptr_t hwnd, std::uint32_t process_id, std::uint32_t thread_id,
           WindowSettings settings = WindowSettings::from(Settings::defaults()));

    [[nodiscard]] std::intptr_t hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] std::uint32_t process_id() const noexcept { return process_id_; }
    [[nodiscard]] std::uint32_t thread_id() const noexcept { return thread_id_; }

    [[nodiscard]] std::string title() const;
    [[nodiscard]] Rect box_rect() const;
    [[nodiscard]] bool is_minimized() const;
    [[nodiscard]] bool is_maximized() const;
    [[nodiscard]] bool is_active() const;

    void activate() const;
    void maximize() const;
    void minimize() const;
    void restore() const;
    void close() const;
    void move_to(std::int32_t left, std::int32_t top) const;
    void resize_to(std::int32_t width, std::int32_t height) const;

    [[nodiscard]] static std::vector<Window> all_windows(
        const WindowSettings& settings = WindowSettings::from(Settings::defaults()));
    [[nodiscard]] static std::optional<Window> active_window(
        const WindowSettings& settings = WindowSettings::from(Settings::defaults()));

    bool operator==(const Window& other) const noexcept { return hwnd_ == other.hwnd_; }

private:
    void check_safety() const;
    void after_mutation() const;

    std::intptr_t hwnd_{0};
    std::uint32_t process_id_{0};
    std::uint32_t thread_id_{0};
    WindowSettings settings_{};
};

}  // namespace autogui
