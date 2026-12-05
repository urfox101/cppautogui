// Test-only stand-ins for the Session members owned by session.cpp, so the
// locate/paste tests link without it. `target` and `display` count their
// calls so tests can prove that argument validation runs before the session
// is touched (rsautogui paste.rs / locate.rs ordering).

#include "locate_test_stubs.hpp"

#include "session.hpp"

#include <utility>

namespace cppautogui::native::parity {

struct Session::ModuleState {};

Session::Session(autogui::AutoGui& gui, autogui::stop::StopLatch& stop, Clock clock)
    : gui_(gui), stop_(stop), clock_(std::move(clock)), modules_(std::make_unique<ModuleState>()) {}

Session::~Session() = default;

void Session::activate(const autogui::Window& window, const Check& check) {
    if (check) {
        check();
    }
    window.activate();
}

std::chrono::steady_clock::time_point Session::now() const {
    return clock_ ? clock_() : std::chrono::steady_clock::now();
}

autogui::Window Session::target(const std::string& key) const {
    ++stub_session_touches().targets;
    stub_session_touches().last_key = key;
    throw autogui::Error(autogui::ErrorCode::InvalidArgument,
                         "unknown/stale target; call windows_list again");
}

Display Session::display(const std::string& key) const {
    ++stub_session_touches().displays;
    stub_session_touches().last_key = key;
    throw autogui::Error(autogui::ErrorCode::InvalidArgument,
                         "unknown/stale display; call displays_list again");
}

SessionTouches& stub_session_touches() {
    static SessionTouches touches;
    return touches;
}

} // namespace cppautogui::native::parity
