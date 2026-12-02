#pragma once
// Call counters of the stubbed Session::target / Session::display.

#include <string>

namespace cppautogui::native::parity {

struct SessionTouches {
    int targets{0};
    int displays{0};
    std::string last_key{};
};

SessionTouches& stub_session_touches();

} // namespace cppautogui::native::parity
