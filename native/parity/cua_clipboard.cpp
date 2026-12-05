#include "cua_tools.hpp"

namespace cppautogui::native::parity {

// TODO(cua-clipboard): implement. Stub keeps the registry linkable.
ToolResult call_cua_clipboard(Session&, const std::string&, const json&, const Check&) {
    throw autogui::Error(autogui::ErrorCode::InvalidArgument, "not implemented");
}

} // namespace cppautogui::native::parity
