#include "autogui/gui.hpp"

#include <algorithm>
#include <cmath>
#include <thread>

#include "autogui/error.hpp"
#include "autogui/failsafe.hpp"
#include "autogui/keys.hpp"

namespace autogui {

KeyHold::KeyHold(AutoGui& gui, std::vector<std::string> keys)
    : gui_(&gui), keys_(std::move(keys)) {}

KeyHold::~KeyHold() noexcept {
    if (gui_ == nullptr) {
        return;
    }
    for (auto it = keys_.rbegin(); it != keys_.rend(); ++it) {
        gui_->release_key_unconditional(*it);
    }
}

AutoGui::AutoGui() : AutoGui(make_default_backend()) {}

AutoGui::AutoGui(std::unique_ptr<Backend> backend)
    : backend_(std::move(backend)),
      settings_(Settings::for_screen(backend_->screen_size().width,
                                     backend_->screen_size().height)) {}

AutoGui::AutoGui(std::unique_ptr<Backend> backend, Settings settings)
    : backend_(std::move(backend)), settings_(std::move(settings)) {}

void AutoGui::check_safety() const {
    if (settings_.stop_key && (stop_latch_.tripped() || stop::chord_down())) {
        throw Error(ErrorCode::Stopped, "stopped by emergency stop chord (Ctrl+Alt+F12)");
    }
    failsafe::check(settings_, backend_->mouse_pos());
}

void AutoGui::after_mutation() const {
    check_safety();
    if (settings_.pause.count() > 0) {
        std::this_thread::sleep_for(settings_.pause);
    }
}

void AutoGui::release_key_unconditional(std::string_view key) noexcept {
    try {
        backend_->key(key, false);
    } catch (...) {
        // Destructor must remain noexcept.
    }
}

Size AutoGui::size() const { return backend_->screen_size(); }

Point AutoGui::position() const { return backend_->mouse_pos(); }

void AutoGui::move_to(std::int32_t x, std::int32_t y, std::chrono::milliseconds duration,
                      const Tween& tween) {
    check_safety();
    const Point start = backend_->mouse_pos();
    if (duration.count() <= 0 || duration < settings_.minimum_duration) {
        backend_->move_mouse(Point{x, y});
        after_mutation();
        return;
    }
    const auto steps = static_cast<std::int32_t>(std::max<std::int64_t>(1, duration.count() / 10));
    const auto step_delay = duration / steps;
    const Tween& curve = tween ? tween : Tween{tweens::linear};
    for (std::int32_t i = 1; i <= steps; ++i) {
        check_safety();
        const double progress = curve(static_cast<double>(i) / static_cast<double>(steps));
        const auto nx = static_cast<std::int32_t>(std::llround(start.x + (x - start.x) * progress));
        const auto ny = static_cast<std::int32_t>(std::llround(start.y + (y - start.y) * progress));
        backend_->move_mouse(Point{nx, ny});
        if (i < steps && step_delay.count() > 0) {
            std::this_thread::sleep_for(step_delay);
        }
    }
    after_mutation();
}

void AutoGui::move_rel(std::int32_t dx, std::int32_t dy, std::chrono::milliseconds duration,
                       const Tween& tween) {
    const Point cur = backend_->mouse_pos();
    move_to(cur.x + dx, cur.y + dy, duration, tween);
}

void AutoGui::click(MouseButton button, std::uint32_t clicks, std::chrono::milliseconds interval) {
    check_safety();
    for (std::uint32_t i = 0; i < clicks; ++i) {
        check_safety();
        backend_->button(button, true);
        backend_->button(button, false);
        if (i + 1 < clicks && interval.count() > 0) {
            std::this_thread::sleep_for(interval);
        }
    }
    after_mutation();
}

void AutoGui::mouse_down(MouseButton button) {
    check_safety();
    backend_->button(button, true);
    after_mutation();
}

void AutoGui::mouse_up(MouseButton button) {
    // Always release button even when fail-safe is tripped, then report fail-safe.
    backend_->button(button, false);
    after_mutation();
}

void AutoGui::drag_to(std::int32_t x, std::int32_t y, std::chrono::milliseconds duration,
                      MouseButton button, const Tween& tween) {
    check_safety();
    backend_->button(button, true);
    struct ReleaseGuard {
        Backend* b;
        MouseButton btn;
        ~ReleaseGuard() noexcept {
            try {
                b->button(btn, false);
            } catch (...) {
            }
        }
    } guard{backend_.get(), button};
    move_to(x, y, duration, tween);
}

void AutoGui::scroll(std::int32_t dy, std::int32_t dx) {
    check_safety();
    backend_->scroll(dy, dx);
    after_mutation();
}

void AutoGui::key_down(std::string_view key) {
    check_safety();
    backend_->key(key, true);
    after_mutation();
}

void AutoGui::key_up(std::string_view key) {
    // Always release key even when fail-safe is tripped, then report fail-safe.
    backend_->key(key, false);
    after_mutation();
}

void AutoGui::press(std::string_view key, std::uint32_t presses,
                    std::chrono::milliseconds interval) {
    check_safety();
    for (std::uint32_t i = 0; i < presses; ++i) {
        check_safety();
        backend_->key(key, true);
        backend_->key(key, false);
        if (i + 1 < presses && interval.count() > 0) {
            std::this_thread::sleep_for(interval);
        }
    }
    after_mutation();
}

void AutoGui::hotkey(const std::vector<std::string_view>& keys) {
    check_safety();
    std::vector<std::string> pressed;
    pressed.reserve(keys.size());
    try {
        for (const auto k : keys) {
            const auto norm = keys::normalize(k);
            if (!norm) {
                throw Error(ErrorCode::InvalidArgument, "unknown key in hotkey");
            }
            backend_->key(*norm, true);
            pressed.push_back(*norm);
        }
    } catch (...) {
        for (auto it = pressed.rbegin(); it != pressed.rend(); ++it) {
            release_key_unconditional(*it);
        }
        throw;
    }
    for (auto it = pressed.rbegin(); it != pressed.rend(); ++it) {
        backend_->key(*it, false);
    }
    after_mutation();
}

void AutoGui::write(std::string_view text) {
    check_safety();
    backend_->text(text);
    after_mutation();
}

KeyHold AutoGui::hold(const std::vector<std::string_view>& keys) {
    check_safety();
    std::vector<std::string> held;
    held.reserve(keys.size());
    try {
        for (const auto k : keys) {
            const auto norm = keys::normalize(k);
            if (!norm) {
                throw Error(ErrorCode::InvalidArgument, "unknown key in hold");
            }
            backend_->key(*norm, true);
            held.push_back(*norm);
        }
    } catch (...) {
        for (auto it = held.rbegin(); it != held.rend(); ++it) {
            release_key_unconditional(*it);
        }
        throw;
    }
    return KeyHold(*this, std::move(held));
}

Screenshot AutoGui::screenshot(std::optional<Rect> region) const {
    check_safety();
    Screenshot shot = backend_->capture(region);
    check_safety();
    return shot;
}

}  // namespace autogui
