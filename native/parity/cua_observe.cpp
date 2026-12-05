#include "cua_tools.hpp"

namespace cppautogui::native::parity {

// TODO(cua-observe): implement. Stub keeps the registry linkable.
ToolResult call_cua_observe(Session&, const std::string&, const json&, const Check&) {
    throw autogui::Error(autogui::ErrorCode::InvalidArgument, "not implemented");
}

} // namespace cppautogui::native::parity
