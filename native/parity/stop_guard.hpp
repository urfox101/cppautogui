#pragma once

#include <autogui/stop.hpp>

namespace cppautogui::native::parity {

// Catch a chord that starts between the SDK latch's background polls.
inline void check_stop(autogui::stop::StopLatch& stop) {
    if (!stop.tripped() && autogui::stop::chord_down()) {
        stop.trip();
    }
    stop.check();
}

} // namespace cppautogui::native::parity
