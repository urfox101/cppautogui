#include "cua_tools.hpp"

namespace cppautogui::native::parity {

// TODO(cua-input): implement. Stub keeps the registry linkable.
ToolResult call_cua_input(Session&, const std::string&, const json&, const Check&) {
    throw autogui::Error(autogui::ErrorCode::InvalidArgument, "not implemented");
}

void cua_release_held_inputs(Session&) noexcept {}

} // namespace cppautogui::native::parity
