// Test-only stand-ins for the Session members owned by session.cpp, so the
// window tests link without it. Behaviour mirrors rsautogui mcp/session.rs
// register/target/display closely enough for the window tools.

#include "module_state.hpp"
#include "session.hpp"
#include "window_info.hpp"

namespace cppautogui::native::parity {

Session::Session(autogui::AutoGui& gui, autogui::stop::StopLatch& stop, Clock clock)
    : gui_(gui), stop_(stop), clock_(std::move(clock)), modules_(std::make_unique<ModuleState>()) {}

Session::~Session() = default;

std::chrono::steady_clock::time_point Session::now() const {
    return clock_ ? clock_() : std::chrono::steady_clock::now();
}

autogui::Window Session::target(const std::string& key) const {
    const auto it = targets_.find(key);
    if (it == targets_.end()) {
        throw autogui::Error(autogui::ErrorCode::InvalidArgument,
                             "unknown/stale target; call windows_list again");
    }
    return it->second;
}

std::vector<json> Session::register_windows(std::vector<autogui::Window> windows,
                                            const Check& check) {
    if (windows.size() > 512) {
        throw autogui::Error(autogui::ErrorCode::InvalidArgument,
                             "over 512 windows; filter by title");
    }
    ++generation_;
    targets_.clear();
    std::vector<json> results;
    std::size_t index = 0;
    for (autogui::Window& window : windows) {
        if (check) {
            check();
        }
        json detail;
        try {
            detail = window_info(window);
        } catch (const autogui::Error& e) {
            if (e.code() == autogui::ErrorCode::WindowNotFound) {
                ++index;
                continue;
            }
            throw;
        }
        const auto process = process_info(window.hwnd());
        detail["pid"] = process ? json(process->first) : json(nullptr);
        detail["class"] = class_name(window.hwnd()) ? json(*class_name(window.hwnd())) : json(nullptr);
        const std::string key = "w" + std::to_string(generation_) + "-" + std::to_string(index++);
        detail["target"] = key;
        targets_.emplace(key, window);
        results.push_back(std::move(detail));
    }
    return results;
}

Display Session::display(const std::string& key) const {
    const auto it = displays_.find(key);
    if (it == displays_.end()) {
        throw autogui::Error(autogui::ErrorCode::InvalidArgument,
                             "unknown/stale display; call displays_list again");
    }
    it->second.validate();
    return it->second;
}

} // namespace cppautogui::native::parity
