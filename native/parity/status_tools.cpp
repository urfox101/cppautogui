// session_status and cursor_position. Port of rsautogui
// crates/control/src/commands/session.rs and the matching arms of
// mcp/session.rs (commit 3e52013).

#include "status_tools.hpp"

#include "display.hpp"
#include "errors.hpp"

#include <autogui/error.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace cppautogui::native::parity {

namespace status {
namespace {

using autogui::Error;
using autogui::ErrorCode;

bool iequals(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c; };
               return lower(x) == lower(y);
           });
}

Finding blocker(std::string code, std::string advice) {
    return Finding{Level::Blocker, std::move(code), std::move(advice)};
}
Finding warning(std::string code, std::string advice) {
    return Finding{Level::Warning, std::move(code), std::move(advice)};
}

} // namespace

std::vector<Finding> assess(const Facts& facts) {
    std::vector<Finding> findings;
    if (facts.session_id == 0U) {
        findings.push_back(blocker(
            "service-session",
            "Session 0 (Windows service) has no interactive desktop. Run in the logged-on "
            "user's session, e.g. a scheduled task set to run only when the user is logged "
            "on."));
    }
    if (facts.connect_state && *facts.connect_state != "active") {
        findings.push_back(blocker(
            "session-not-active",
            "This session is disconnected, so Windows stops rendering it. Reconnect, or "
            "before leaving Remote Desktop run scripts/rdp-to-console.ps1 to keep the "
            "desktop on the console."));
    }
    const std::string* desktop = facts.input_desktop.ok() ? &*facts.input_desktop.value : nullptr;
    const std::size_t before = findings.size();
    if (facts.locked == true || (desktop != nullptr && iequals(*desktop, "Winlogon"))) {
        findings.push_back(blocker("locked",
                                   "Windows is locked or on the sign-in screen. A user must "
                                   "sign in; automation cannot bypass the lock."));
    } else if (desktop != nullptr && iequals(*desktop, "Screen-saver")) {
        findings.push_back(blocker(
            "screensaver-running",
            "A screen saver owns the input desktop. Run `screensaver stop`, then `screensaver "
            "pause` during automation."));
    } else if (!facts.input_desktop.ok()) {
        findings.push_back(blocker(
            "input-desktop-unavailable",
            "The input desktop cannot be opened from this process (locked, secure desktop, or "
            "different session)."));
    }
    const bool rdp_active = facts.remote && facts.connect_state == std::string("active");
    if (!facts.cursor) {
        // An unlocked, connected RDP session that denies cursor access is the
        // classic "client minimized" state: Windows suppresses its rendering.
        if (rdp_active && findings.size() == before) {
            findings.push_back(blocker(
                "remote-not-rendering",
                "Remote Desktop session is connected but not rendering (client minimized or "
                "display suppressed). Restore the client window; on the client PC set "
                "HKCU\\Software\\Microsoft\\Terminal "
                "Server Client\\RemoteDesktop_SuppressWhenMinimized=2 (DWORD), or move the "
                "session to the console with scripts/rdp-to-console.ps1."));
        } else {
            findings.push_back(blocker(
                "cursor-unavailable",
                "The desktop cursor cannot be read, so input cannot be verified."));
        }
    }
    if (!facts.displays.ok()) {
        findings.push_back(
            blocker("displays-unavailable", "Active displays cannot be enumerated."));
    } else if (facts.displays.value->empty()) {
        findings.push_back(blocker(
            "no-active-display",
            "No active display output. Without a monitor, install the optional virtual display "
            "(scripts/virtual-display.ps1) or attach an HDMI/DP dummy plug."));
    } else if (!std::any_of(facts.displays.value->begin(), facts.displays.value->end(),
                            [](const DisplayFact& d) { return d.primary; })) {
        findings.push_back(warning(
            "no-primary-display",
            "No display reports itself as primary; default APIs and fail-safe corners use the "
            "primary monitor."));
    }
    if (facts.capture) {
        // The probe runs through AutoGui, whose fail-safe needs the cursor; a
        // cursor blocker above already explains that failure.
        if (!facts.capture->captured && facts.cursor) {
            findings.push_back(
                blocker("capture-failed", "Reading primary-monitor pixels failed."));
        } else if (facts.capture->captured && facts.capture->uniform) {
            findings.push_back(warning(
                "capture-uniform",
                "The probe area is a single colour. It may be an empty wallpaper or an "
                "unrendered desktop; confirm by capturing a real app."));
        }
    }
    if (rdp_active && facts.cursor) {
        findings.push_back(warning(
            "remote-session",
            "Remote Desktop session: minimizing or disconnecting the client stops rendering. "
            "Keep the client window restored, or move the session to the console with "
            "scripts/rdp-to-console.ps1 before leaving."));
    }
    return findings;
}

bool ready(const std::vector<Finding>& findings) noexcept {
    return std::none_of(findings.begin(), findings.end(),
                        [](const Finding& f) { return f.level == Level::Blocker; });
}

bool uniform(const std::vector<std::uint8_t>& pixels) noexcept {
    for (std::size_t i = 3; i + 3 <= pixels.size(); i += 3) {
        if (pixels[i] != pixels[0] || pixels[i + 1] != pixels[1] || pixels[i + 2] != pixels[2]) {
            return false;
        }
    }
    return true;
}

json to_json(const Facts& facts, const std::vector<Finding>& findings) {
    json displays;
    if (facts.displays.ok()) {
        displays = json::array();
        for (const DisplayFact& d : *facts.displays.value) {
            displays.push_back(
                {{"device_name", d.name},
                 {"primary", d.primary},
                 {"rect",
                  {{"left", d.bounds.left},
                   {"top", d.bounds.top},
                   {"width", d.bounds.width},
                   {"height", d.bounds.height}}}});
        }
    } else {
        displays = {{"error", facts.displays.error}};
    }
    json capture = nullptr;
    if (facts.capture) {
        capture = facts.capture->captured
                      ? json{{"ok", true}, {"uniform", facts.capture->uniform}}
                      : json{{"ok", false}, {"error", facts.capture->error}};
    }
    const auto optional_u32 = [](const std::optional<std::uint32_t>& v) {
        return v ? json(*v) : json(nullptr);
    };
    json list = json::array();
    for (const Finding& f : findings) {
        list.push_back({{"level", f.level == Level::Blocker ? "blocker" : "warning"},
                        {"code", f.code},
                        {"advice", f.advice}});
    }
    return {
        {"ready", ready(findings)},
        {"session_id", optional_u32(facts.session_id)},
        {"console_session_id", optional_u32(facts.console_session_id)},
        {"on_console", facts.session_id.has_value() && facts.session_id == facts.console_session_id},
        {"remote", facts.remote},
        {"connect_state", facts.connect_state ? json(*facts.connect_state) : json(nullptr)},
        {"locked", facts.locked ? json(*facts.locked) : json(nullptr)},
        {"input_desktop",
         facts.input_desktop.ok() ? json(*facts.input_desktop.value)
                                  : json{{"error", facts.input_desktop.error}}},
        {"cursor_access", facts.cursor},
        {"displays", std::move(displays)},
        {"primary_capture_probe", std::move(capture)},
        {"findings", std::move(list)},
    };
}

namespace {

// ---- Windows queries ---------------------------------------------------------

constexpr DWORD kSessionInfoEx = 25; // WTSSessionInfoEx
constexpr LONG kSessionLock = 0;     // WTS_SESSIONSTATE_LOCK
constexpr LONG kSessionUnlock = 1;   // WTS_SESSIONSTATE_UNLOCK
constexpr DWORD kOperationInProgress = 329; // ERROR_OPERATION_IN_PROGRESS

// Layout of WTSINFOEXW (not in the MinGW headers); only Level, SessionState
// and SessionFlags are read, but the size gates the read like Rust does.
struct InfoExLevel1 {
    ULONG session_id;
    LONG session_state;
    LONG session_flags;
    WCHAR winstation_name[33];
    WCHAR user_name[21];
    WCHAR domain_name[18];
    LARGE_INTEGER times[5];
    DWORD counters[6];
};
struct InfoEx {
    DWORD level;
    InfoExLevel1 level1;
};

struct WtsDeleter {
    void operator()(void* p) const noexcept { WTSFreeMemory(p); }
};

const char* state_name(LONG state) noexcept {
    switch (state) {
    case WTSActive:
        return "active";
    case WTSConnected:
        return "connected";
    case WTSConnectQuery:
        return "connect-query";
    case WTSShadow:
        return "shadow";
    case WTSDisconnected:
        return "disconnected";
    case WTSIdle:
        return "idle";
    case WTSListen:
        return "listen";
    case WTSReset:
        return "reset";
    case WTSDown:
        return "down";
    case WTSInit:
        return "init";
    default:
        return "unknown";
    }
}

// Connect state and lock flag from WTSSessionInfoEx (Windows 8+ semantics).
std::pair<std::optional<std::string>, std::optional<bool>> session_info(DWORD session) {
    LPWSTR raw = nullptr;
    DWORD bytes = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                    static_cast<WTS_INFO_CLASS>(kSessionInfoEx), &raw,
                                    &bytes) == FALSE ||
        raw == nullptr) {
        return {};
    }
    const std::unique_ptr<void, WtsDeleter> buffer(raw);
    if (bytes < sizeof(InfoEx)) {
        return {};
    }
    InfoEx info{};
    std::copy_n(static_cast<const std::byte*>(buffer.get()), sizeof(InfoEx),
                reinterpret_cast<std::byte*>(&info));
    if (info.level != 1) {
        return {};
    }
    std::optional<bool> locked;
    if (info.level1.session_flags == kSessionLock) {
        locked = true;
    } else if (info.level1.session_flags == kSessionUnlock) {
        locked = false;
    }
    return {std::string(state_name(info.level1.session_state)), locked};
}

// Rust std::io::Error::from_raw_os_error Display on Windows.
std::string os_error_text(DWORD code) {
    std::array<wchar_t, 512> buffer{};
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                        nullptr, code, 0, buffer.data(),
                                        static_cast<DWORD>(buffer.size()), nullptr);
    std::string text;
    if (length > 0) {
        const int size = WideCharToMultiByte(CP_UTF8, 0, buffer.data(), static_cast<int>(length),
                                             nullptr, 0, nullptr, nullptr);
        text.assign(static_cast<std::size_t>(std::max(size, 0)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, buffer.data(), static_cast<int>(length), text.data(), size,
                            nullptr, nullptr);
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) {
            text.pop_back();
        }
    } else {
        text = "Unknown error";
    }
    return text + " (os error " + std::to_string(code) + ")";
}

// The Display text of Rust's win_error(operation).
std::string win_error(const char* operation) {
    const DWORD code = GetLastError();
    if (code == ERROR_ACCESS_DENIED) {
        return std::string("permission denied: ") + operation;
    }
    if (code == kOperationInProgress) {
        return std::string("io: ") + operation +
               ": Windows reports a power-saving or lock transition "
               "(ERROR_OPERATION_IN_PROGRESS, " +
               std::to_string(code) + ")";
    }
    return std::string("io: ") + operation + ": " + os_error_text(code);
}

struct DesktopCloser {
    void operator()(HDESK desk) const noexcept { CloseDesktop(desk); }
};

// Name of the input desktop (Rust screensaver_windows::input_desktop).
Fallible<std::string> input_desktop() {
    HDESK raw = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (raw == nullptr) {
        return Fallible<std::string>::failure(win_error("OpenInputDesktop(read)"));
    }
    const std::unique_ptr<std::remove_pointer_t<HDESK>, DesktopCloser> desktop(raw);
    std::array<wchar_t, 256> name{};
    DWORD needed = 0;
    if (GetUserObjectInformationW(desktop.get(), UOI_NAME, name.data(),
                                  static_cast<DWORD>(name.size() * sizeof(wchar_t)),
                                  &needed) == FALSE) {
        return Fallible<std::string>::failure(win_error("GetUserObjectInformationW"));
    }
    const auto length = static_cast<int>(std::wstring_view(name.data()).size());
    const int size =
        WideCharToMultiByte(CP_UTF8, 0, name.data(), length, nullptr, 0, nullptr, nullptr);
    std::string text(static_cast<std::size_t>(std::max(size, 0)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, name.data(), length, text.data(), size, nullptr, nullptr);
    return Fallible<std::string>::success(std::move(text));
}

// 64x64 (or smaller) centre of the primary display, read through the
// fail-safe like AutoGui::screenshot_display_region.
Probe probe(autogui::AutoGui& gui, const std::vector<Display>& displays) {
    const auto primary =
        std::find_if(displays.begin(), displays.end(), [](const Display& d) { return d.is_primary(); });
    if (primary == displays.end()) {
        return Probe::failed("no primary display");
    }
    const autogui::Rect b = primary->bounds();
    const std::int32_t side = std::min({64, b.width, b.height});
    const autogui::Rect region{b.left + (b.width - side) / 2, b.top + (b.height - side) / 2, side,
                               side};
    try {
        gui.check_safety();
        const autogui::Screenshot frame = primary->capture(region);
        gui.check_safety();
        return Probe::ok(uniform(frame.pixels()));
    } catch (const Error& e) {
        return Probe::failed(error_message(e));
    }
}

} // namespace

Facts gather(autogui::AutoGui& gui) {
    Facts facts;
    DWORD session = 0;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &session) != FALSE) {
        facts.session_id = static_cast<std::uint32_t>(session);
    }
    const DWORD console = WTSGetActiveConsoleSessionId();
    if (console != 0xFFFFFFFFU) {
        facts.console_session_id = static_cast<std::uint32_t>(console);
    }
    facts.remote = GetSystemMetrics(SM_REMOTESESSION) != 0;
    if (facts.session_id) {
        std::tie(facts.connect_state, facts.locked) = session_info(*facts.session_id);
    }
    facts.input_desktop = input_desktop();
    POINT point{};
    facts.cursor = GetCursorPos(&point) != FALSE;
    try {
        const std::vector<Display> displays = Display::all();
        std::vector<DisplayFact> list;
        list.reserve(displays.size());
        for (const Display& d : displays) {
            list.push_back(DisplayFact{d.name(), d.bounds(), d.is_primary()});
        }
        facts.displays = Fallible<std::vector<DisplayFact>>::success(std::move(list));
        facts.capture = probe(gui, displays);
    } catch (const Error& e) {
        facts.displays = Fallible<std::vector<DisplayFact>>::failure(error_message(e));
    }
    return facts;
}

} // namespace status

namespace {

using autogui::Error;
using autogui::ErrorCode;

constexpr const char* kCoordinates = "windows desktop physical pixels; origin at primary top-left";

} // namespace

ToolResult call_status(Session& session, const std::string& name, const json& args,
                       const Check& check_in) {
    if (name != "session_status" && name != "cursor_position") {
        throw Error(ErrorCode::InvalidArgument, "unknown tool");
    }
    [[maybe_unused]] const Args none(args, {}, "struct Empty");
    if (check_in) {
        check_in();
    }
    if (name == "session_status") {
        const status::Facts facts = status::gather(session.gui());
        return ToolResult{status::to_json(facts, status::assess(facts))};
    }
    const autogui::Point point = session.gui().position();
    return ToolResult{json{{"x", point.x}, {"y", point.y}, {"coordinates", kCoordinates}}};
}

} // namespace cppautogui::native::parity
