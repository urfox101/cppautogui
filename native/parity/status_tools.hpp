#pragma once
// session_status and cursor_position. Port of rsautogui
// crates/control/src/commands/session.rs (Facts, assess, to_json, gather) and
// the two read-only arms of mcp/session.rs Session::dispatch (commit
// 3e52013). assess and to_json are pure so they can be tested on synthetic
// facts.

#include "session.hpp"

#include <autogui/types.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace cppautogui::native::parity {

// session_status and cursor_position.
ToolResult call_status(Session&, const std::string& name, const json& args, const Check&);

namespace status {

struct DisplayFact {
    std::string name;
    autogui::Rect bounds;
    bool primary;
    bool operator==(const DisplayFact&) const = default;
};

// Real pixels were read (`uniform`: every pixel identical) or the read failed.
struct Probe {
    bool captured{false};
    bool uniform{false};
    std::string error{}; // when !captured
    [[nodiscard]] static Probe ok(bool uniform) { return Probe{true, uniform, {}}; }
    [[nodiscard]] static Probe failed(std::string error) {
        return Probe{false, false, std::move(error)};
    }
};

// Either a value or the error text (Rust Result<T, String>).
template <class T> struct Fallible {
    std::optional<T> value{};
    std::string error{};
    [[nodiscard]] bool ok() const noexcept { return value.has_value(); }
    [[nodiscard]] static Fallible success(T v) { return Fallible{std::move(v), {}}; }
    [[nodiscard]] static Fallible failure(std::string e) { return Fallible{std::nullopt, std::move(e)}; }
};

struct Facts {
    std::optional<std::uint32_t> session_id{};
    std::optional<std::uint32_t> console_session_id{};
    bool remote{false};
    std::optional<std::string> connect_state{}; // WTS state: "active", "disconnected", ...
    std::optional<bool> locked{};
    Fallible<std::string> input_desktop{};
    bool cursor{false};
    Fallible<std::vector<DisplayFact>> displays{};
    std::optional<Probe> capture{};
};

enum class Level { Blocker, Warning };

struct Finding {
    Level level;
    std::string code;
    std::string advice;
    bool operator==(const Finding&) const = default;
};

// Pure decision logic (Rust assess); findings keep the Rust order.
[[nodiscard]] std::vector<Finding> assess(const Facts& facts);
[[nodiscard]] bool ready(const std::vector<Finding>& findings) noexcept;
// True when every byte of the RGB buffer's pixels equals the first pixel.
[[nodiscard]] bool uniform(const std::vector<std::uint8_t>& pixels) noexcept;
// The session_status result object (Rust to_json).
[[nodiscard]] json to_json(const Facts& facts, const std::vector<Finding>& findings);

// Reads the current process's Windows session. `gui` supplies the fail-safe
// check of the primary-monitor capture probe. Never changes anything.
[[nodiscard]] Facts gather(autogui::AutoGui& gui);

} // namespace status
} // namespace cppautogui::native::parity
