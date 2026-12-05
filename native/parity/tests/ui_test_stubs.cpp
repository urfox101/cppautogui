// Test-only stand-ins for the Session members the ui module uses, so
// ui_test links without session.cpp and the sibling modules. The real
// definitions live in session.cpp (core agent); the ui_state() accessor is
// added by the lead at integration.
#include "module_state.hpp"
#include "ui_state.hpp"

#include <utility>

namespace cppautogui::native::parity {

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
    const auto found = targets_.find(key);
    if (found == targets_.end()) {
        throw autogui::Error(autogui::ErrorCode::InvalidArgument,
                             "unknown/stale target; call windows_list again");
    }
    return found->second;
}

std::vector<json> Session::register_windows(std::vector<autogui::Window> windows, const Check&) {
    ++generation_;
    targets_.clear();
    std::vector<json> out;
    for (std::size_t i = 0; i < windows.size(); ++i) {
        const std::string key = "w" + std::to_string(generation_) + "-" + std::to_string(i);
        targets_.emplace(key, windows[i]);
        out.push_back(json{{"target", key}});
    }
    return out;
}

UiState& ui_state(Session& session) { return session.modules().get<UiState>("ui"); }

} // namespace cppautogui::native::parity
