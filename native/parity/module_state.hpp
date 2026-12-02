#pragma once
// Definition of the opaque Session::ModuleState declared in session.hpp.
// Each module keeps its own per-connection state (for example the UI
// Automation client and element refs, rsautogui Session::ui) in a named,
// typed slot, without session.cpp knowing the type:
//
//     auto& ui = session.modules().get<UiState>("ui");
//
// The slot is created with T{} on first use and destroyed with the Session,
// in reverse creation order, before the window targets and displays.

#include "session.hpp"

#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <typeindex>
#include <typeinfo>
#include <utility>
#include <vector>

namespace cppautogui::native::parity {

struct Session::ModuleState {
    ModuleState() = default;
    ModuleState(const ModuleState&) = delete;
    ModuleState& operator=(const ModuleState&) = delete;
    ~ModuleState() {
        // Reverse creation order, like members of one struct.
        while (!order_.empty()) {
            slots_.erase(order_.back());
            order_.pop_back();
        }
    }

    // The state stored under `key`, created with T{} on first use. Throws
    // std::logic_error when `key` already holds a different type.
    template <class T> T& get(std::string_view key) {
        const auto it = slots_.find(key);
        if (it == slots_.end()) {
            auto object = std::make_shared<T>();
            T& ref = *object;
            slots_.emplace(std::string(key), Slot{std::type_index(typeid(T)), std::move(object)});
            order_.emplace_back(key);
            return ref;
        }
        if (it->second.type != std::type_index(typeid(T))) {
            throw std::logic_error("module state slot holds another type: " + std::string(key));
        }
        return *static_cast<T*>(it->second.object.get());
    }

    // True when `key` has been created.
    [[nodiscard]] bool has(std::string_view key) const { return slots_.find(key) != slots_.end(); }

    // Destroys the state under `key` (no-op when absent).
    void reset(std::string_view key) {
        const auto it = slots_.find(key);
        if (it == slots_.end()) {
            return;
        }
        slots_.erase(it);
        std::erase(order_, std::string(key));
    }

  private:
    struct Slot {
        std::type_index type;
        std::shared_ptr<void> object; // keeps T's deleter
    };
    std::map<std::string, Slot, std::less<>> slots_;
    std::vector<std::string> order_;
};

} // namespace cppautogui::native::parity
