#pragma once
// Extensions inspired by trycua/cua's cua-driver tool set. They are served
// after the 27 rsautogui tools and screen_size and never change those
// definitions. Each module validates its own arguments before any side effect.

#include "session.hpp"

#include <autogui/backend.hpp>

#include <cstddef>
#include <functional>
#include <optional>
#include <array>
#include <string>
#include <string_view>

namespace cppautogui::native::parity {

// Definitions of every extension tool, in tools/list order:
// input, clipboard, observe, recording (native/parity/cua/*.json).
[[nodiscard]] const json& cua_definitions();
[[nodiscard]] bool is_cua_tool(std::string_view name) noexcept;
// Tools that still run after the stop chord (they only read, or only release).
// `arguments` lets mouse_up allow itself only without coordinates.
[[nodiscard]] bool cua_allowed_after_stop(std::string_view name, const json& arguments) noexcept;
// Tools that leave the latest capture proof usable.
[[nodiscard]] bool cua_preserves_proof(std::string_view name) noexcept;

// Dispatches one extension tool to its module.
ToolResult call_cua(Session&, const std::string& name, const json& args, const Check&);

// Session::call hook around every tool call (top-level and `run` steps):
// `dispatch` runs the tool; the call is appended to an active recording,
// and once the stop chord is latched every held key and button is released.
// `depth` overrides Session::depth() for calls that bypass Session::call
// (the legacy route of VisualSession).
ToolResult cua_around_call(Session&, const std::string& name, const json& arguments,
                           const std::function<ToolResult()>& dispatch,
                           std::optional<std::size_t> depth = std::nullopt);

// Module entry points (one source file each).
// cua_input.cpp: key_down, key_up, mouse_down, mouse_up, release_inputs
ToolResult call_cua_input(Session&, const std::string& name, const json& args, const Check&);
// Releases every key and button the session holds. Never throws and is
// idempotent. Called by the Session destructor, after any call that ends
// with the stop chord latched (backstop), and by VisualSession's stop
// watcher thread the moment the chord trips, even while a long read-only
// call runs. Thread-safe: it touches only the held-input ledger and, through
// the release operations set by cua_set_release_backend, the backend.
void cua_release_held_inputs(Session&) noexcept;
// Routes the watcher, backstop, shutdown, key_up and release_inputs straight
// to `backend`, which must be thread-safe and outlive the Session. A failed
// release leaves the hold in the ledger for another attempt.
void cua_set_release_backend(Session&, autogui::Backend& backend);
// The buttons held by mouse_down, indexed by autogui::MouseButton. A failed
// call must not release them; only the stop chord, mouse_up, release_inputs
// and the end of the connection do.
[[nodiscard]] std::array<bool, 3> cua_held_button_mask(Session&) noexcept;
// cua_clipboard.cpp: clipboard_read, clipboard_write
ToolResult call_cua_clipboard(Session&, const std::string& name, const json& args, const Check&);
// cua_observe.cpp: zoom, get_window_state, list_apps, health_report
ToolResult call_cua_observe(Session&, const std::string& name, const json& args, const Check&);
// cua_recording.cpp: start_recording, stop_recording, recording_status
ToolResult call_cua_recording(Session&, const std::string& name, const json& args, const Check&);
// Runs `dispatch` and, while recording, appends the call (ok or failed) to
// the trajectory. The recording tools themselves are not recorded.
ToolResult cua_record_call(Session&, const std::string& name, const json& arguments,
                           const std::function<ToolResult()>& dispatch,
                           std::optional<std::size_t> depth = std::nullopt);
// The legacy tool catalog (native/tools.json) used as the redaction fallback
// for recorded arguments; `catalog` must outlive the Session.
void cua_set_legacy_catalog(Session&, const json* catalog);

} // namespace cppautogui::native::parity
