// zoom, get_window_state, list_apps and health_report: read-only extension
// tools inspired by trycua/cua. None of them sends input.

#include "cua_observe.hpp"

#include "cua_tools.hpp"
#include "capture_tools.hpp"
#include "errors.hpp"
#include "png_encoder.hpp"
#include "screensaver_tools.hpp"
#include "status_tools.hpp"

#include <autogui/dpi.hpp>
#include <autogui/error.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <exception>
#include <map>
#include <set>
#include <thread>
#include <utility>

namespace cppautogui::native::parity {
namespace observe {
namespace {

using autogui::Error;
using autogui::ErrorCode;
using autogui::Rect;
using autogui::Size;

std::string lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

// Length in bytes of the UTF-8 sequence starting at text[i]; 1 for anything
// invalid so truncation never reads past the end.
std::size_t sequence_length(std::string_view text, std::size_t i) noexcept {
    const auto lead = static_cast<unsigned char>(text[i]);
    std::size_t length = 1;
    if (lead >= 0xF0 && lead < 0xF8) length = 4;
    else if (lead >= 0xE0) length = lead < 0xF0 ? 3 : 1;
    else if (lead >= 0xC2 && lead < 0xE0) length = 2;
    if (i + length > text.size()) return 1;
    for (std::size_t k = 1; k < length; ++k) {
        if ((static_cast<unsigned char>(text[i + k]) & 0xC0U) != 0x80U) return 1;
    }
    return length;
}

} // namespace

void check_zoom_rect(Size image, std::int32_t x, std::int32_t y, std::int32_t width,
                     std::int32_t height) {
    if (width < 1 || height < 1) {
        throw Error(ErrorCode::InvalidArgument, "zoom width and height must be at least 1");
    }
    if (x < 0 || y < 0 || static_cast<std::int64_t>(x) + width > image.width ||
        static_cast<std::int64_t>(y) + height > image.height) {
        throw Error(ErrorCode::InvalidArgument,
                    "zoom rectangle must lie inside the captured image (" +
                        std::to_string(image.width) + "x" + std::to_string(image.height) + ")");
    }
}

Rect frame_rect(Rect source, Size image, Size frame) {
    const auto iw = std::max<std::int64_t>(image.width, 1);
    const auto ih = std::max<std::int64_t>(image.height, 1);
    const auto axis = [](std::int64_t start, std::int64_t length, std::int64_t from,
                         std::int64_t to) {
        const auto lo = start * to / from;
        auto hi = ((start + length) * to + from - 1) / from;
        hi = std::min(hi, to);
        const auto first = std::min(lo, std::max<std::int64_t>(to - 1, 0));
        return std::pair{first, std::max(hi, first + 1)};
    };
    const auto [x0, x1] = axis(source.left, source.width, iw, frame.width);
    const auto [y0, y1] = axis(source.top, source.height, ih, frame.height);
    return Rect{static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0),
                static_cast<std::int32_t>(x1 - x0), static_cast<std::int32_t>(y1 - y0)};
}

void check_zoom_proof(const std::optional<CaptureProof>& proof,
                      const std::optional<std::string>& target,
                      const std::optional<std::string>& display, std::string_view id,
                      std::chrono::steady_clock::time_point now) {
    if (!proof) {
        throw Error(ErrorCode::InvalidArgument,
                    "no unused capture; call capture or display_capture first");
    }
    if (target.has_value() == display.has_value()) {
        throw Error(ErrorCode::InvalidArgument,
                    "supply exactly one of target (window capture) or display (display_capture)");
    }
    bool bound = false;
    if (proof->target && target) {
        bound = *proof->target == *target;
    } else if (!proof->target && display) {
        bound = proof->display == display;
    }
    if (!bound || proof->id != id) {
        throw Error(ErrorCode::InvalidArgument,
                    "capture does not match target/display/id; capture again");
    }
    proof->fresh(now);
}

std::string truncate_title(std::string_view title) {
    std::size_t count = 0;
    std::size_t i = 0;
    std::size_t cut = 0; // byte offset after max_title_chars - 3 code points
    while (i < title.size()) {
        if (count == max_title_chars - 3) cut = i;
        i += sequence_length(title, i);
        ++count;
    }
    if (count <= max_title_chars) return std::string(title);
    return std::string(title.substr(0, cut)) + "...";
}

json group_apps(const std::vector<AppWindow>& windows) {
    struct Group {
        AppWindow first;
        std::size_t count{0};
        std::vector<std::string> titles;
        bool foreground{false};
    };
    std::map<std::uint32_t, Group> groups;
    for (const AppWindow& w : windows) {
        auto [it, fresh] = groups.try_emplace(w.pid, Group{w, 0, {}, false});
        Group& g = it->second;
        if (!fresh) {
            if (g.first.process.empty()) g.first.process = w.process;
            if (!g.first.path) g.first.path = w.path;
        }
        ++g.count;
        g.foreground = g.foreground || w.foreground;
        if (!w.title.empty() && g.titles.size() < max_titles) {
            g.titles.push_back(truncate_title(w.title));
        }
    }
    std::vector<const Group*> order;
    for (const auto& entry : groups) order.push_back(&entry.second);
    std::stable_sort(order.begin(), order.end(), [](const Group* a, const Group* b) {
        const auto an = lower(a->first.process);
        const auto bn = lower(b->first.process);
        return an != bn ? an < bn : a->first.pid < b->first.pid;
    });
    json apps = json::array();
    for (const Group* g : order) {
        apps.push_back({
            {"pid", g->first.pid},
            {"process", g->first.process},
            {"path", g->first.path ? json(*g->first.path) : json(nullptr)},
            {"windows", g->count},
            {"titles", g->titles},
            {"foreground", g->foreground},
        });
    }
    return apps;
}

json health_problems(const HealthFacts& facts) {
    json problems = json::array();
    std::set<std::string> seen;
    const auto add = [&](std::string code, std::string hint) {
        if (!seen.insert(code).second) return;
        problems.push_back({{"code", std::move(code)}, {"hint", std::move(hint)}});
    };
    if (facts.stopped) {
        add("stopped",
            "The user pressed Ctrl+Alt+F12. Do not resume input; ask the user and restart the "
            "MCP session.");
    }
    for (const status::Finding& finding : facts.session_findings) {
        add(finding.code, finding.advice);
    }
    if (facts.uia_available == false) {
        add("uia-unavailable",
            "UI Automation cannot be created, so ui_snapshot, ui_click, ui_set_value and ui_wait "
            "fail. Use pixel tools (capture, click_at) instead.");
    }
    if (facts.dpi_awareness == "unaware") {
        add("dpi-unaware",
            "The process is not DPI aware, so window and pointer coordinates may be virtualized. "
            "Restart the server with per-monitor DPI awareness.");
    }
    if (facts.screensaver_active == true) {
        add("screensaver-enabled",
            "The screen saver is enabled and can start during a long task. Use `screensaver` "
            "pause for the duration of the automation.");
    }
    for (const ProbeFailure& failure : facts.failures) {
        add("probe-" + failure.probe + "-failed",
            "Probe " + failure.probe + " failed: " + failure.detail);
    }
    return problems;
}

} // namespace observe

namespace {

using autogui::Error;
using autogui::ErrorCode;
using autogui::Rect;

// ---- zoom --------------------------------------------------------------------

ToolResult zoom(Session& session, const json& args, const Check& check) {
    const Args a(args, {"capture_id", "target", "display", "x", "y", "width", "height", "max_width"},
                 "struct Zoom");
    const auto id = a.string("capture_id");
    const auto target = a.opt_string("target");
    const auto display = a.opt_string("display");
    const auto x = a.i32("x");
    const auto y = a.i32("y");
    const auto width = a.i32("width");
    const auto height = a.i32("height");
    const auto max_width = a.opt_u32("max_width");
    check_max_width(max_width);
    observe::check_zoom_proof(session.capture, target, display, id, session.now());
    const CaptureProof& proof = *session.capture; // read only: the proof stays usable
    observe::check_zoom_rect(proof.image, x, y, width, height);
    const Rect source{x, y, width, height};
    const autogui::Size frame_size{static_cast<std::int32_t>(proof.frame.width()),
                                   static_cast<std::int32_t>(proof.frame.height())};
    const Rect in_frame = observe::frame_rect(source, proof.image, frame_size);
    if (check) check();
    const auto cropped = crop(proof.frame, in_frame);
    auto encoded = encode_png(cropped, max_width);
    const Rect region{proof.region.left + in_frame.left, proof.region.top + in_frame.top,
                      in_frame.width, in_frame.height};
    json metadata = {
        {"capture_id", id},
        {"target", target ? json(*target) : json(nullptr)},
        {"display", display ? json(*display) : json(nullptr)},
        {"region", rect_json(region)},
        {"source", rect_json(source)},
        {"coordinates", "windows desktop physical pixels"},
        {"note", "zoom reads the stored capture; capture_id stays valid for one input within 60 "
                 "seconds of the capture and uses the original image coordinates"},
    };
    image_metadata(metadata, encoded.image, region);
    return ToolResult{std::move(metadata), std::move(encoded.png_base64)};
}

// ---- get_window_state --------------------------------------------------------

ToolResult window_state(Session& session, const json& args, const Check& check) {
    const Args a(args, {"target", "max_width"}, "struct WindowState");
    const auto target = a.string("target");
    const auto max_width = a.opt_u32("max_width");
    check_max_width(max_width);
    (void)session.target(target); // fail on a stale target before any side effect
    // Taking a capture changes focus, so the previous proof ends here.
    session.capture.reset();
    auto ui = call_ui(session, "ui_snapshot", json{{"target", target}}, check);
    json capture_args = {{"target", target}};
    if (max_width) capture_args["max_width"] = *max_width;
    auto shot = call_capture(session, "capture", capture_args, check);
    json merged = {{"target", target}, {"ui", std::move(ui.data)}, {"capture", std::move(shot.data)}};
    return ToolResult{std::move(merged), std::move(shot.png_base64)};
}

// ---- Win32 helpers -----------------------------------------------------------

std::string utf8(const wchar_t* text, int length) {
    if (length <= 0) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(std::max(size, 0)), '\0');
    if (size > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), size, nullptr, nullptr);
    }
    return out;
}

std::string base_name(const std::string& path) {
    const auto at = path.find_last_of("\\/");
    return at == std::string::npos ? path : path.substr(at + 1);
}

template <class Fn> Fn proc(const wchar_t* module, const char* name) {
    HMODULE handle = GetModuleHandleW(module);
    if (handle == nullptr) handle = LoadLibraryW(module);
    return handle == nullptr ? nullptr : reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(handle, name)));
}

bool cloaked(HWND hwnd) {
    using Fn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
    static const Fn get = proc<Fn>(L"dwmapi.dll", "DwmGetWindowAttribute");
    DWORD value = 0;
    constexpr DWORD dwmwa_cloaked = 14;
    return get != nullptr && SUCCEEDED(get(hwnd, dwmwa_cloaked, &value, sizeof value)) && value != 0;
}

struct HandleCloser {
    void operator()(HANDLE h) const noexcept { CloseHandle(h); }
};
using Handle = std::unique_ptr<std::remove_pointer_t<HANDLE>, HandleCloser>;

std::optional<std::string> image_path(DWORD pid) {
    const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) return std::nullopt;
    std::wstring buffer(32768, L'\0');
    auto size = static_cast<DWORD>(buffer.size());
    if (QueryFullProcessImageNameW(process.get(), 0, buffer.data(), &size) == FALSE) {
        return std::nullopt;
    }
    return utf8(buffer.data(), static_cast<int>(size));
}

std::map<DWORD, std::string> process_names() {
    std::map<DWORD, std::string> names;
    const Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot || snapshot.get() == INVALID_HANDLE_VALUE) return names;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    for (BOOL more = Process32FirstW(snapshot.get(), &entry); more != FALSE;
         more = Process32NextW(snapshot.get(), &entry)) {
        names.emplace(entry.th32ProcessID,
                      utf8(entry.szExeFile, static_cast<int>(std::wstring_view(entry.szExeFile).size())));
    }
    return names;
}

struct Enumeration {
    std::vector<HWND> windows;
};

BOOL CALLBACK collect(HWND hwnd, LPARAM param) {
    auto& list = *reinterpret_cast<Enumeration*>(param);
    if (IsWindowVisible(hwnd) != FALSE && !cloaked(hwnd)) list.windows.push_back(hwnd);
    return TRUE;
}

ToolResult list_apps(const json& args, const Check& check) {
    const Args a(args, {}, "struct Empty");
    (void)a;
    Enumeration list;
    EnumWindows(collect, reinterpret_cast<LPARAM>(&list));
    DWORD foreground_pid = 0;
    if (const HWND front = GetForegroundWindow()) GetWindowThreadProcessId(front, &foreground_pid);
    std::map<DWORD, std::optional<std::string>> paths;
    std::optional<std::map<DWORD, std::string>> names;
    std::vector<observe::AppWindow> windows;
    for (const HWND hwnd : list.windows) {
        if (check) check();
        std::array<wchar_t, 512> text{};
        const int length = GetWindowTextW(hwnd, text.data(), static_cast<int>(text.size()));
        if (length <= 0) continue; // untitled helper windows are not apps
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0) continue;
        auto found = paths.find(pid);
        if (found == paths.end()) found = paths.emplace(pid, image_path(pid)).first;
        observe::AppWindow window;
        window.pid = pid;
        window.path = found->second;
        if (window.path) {
            window.process = base_name(*window.path);
        } else {
            if (!names) names = process_names();
            const auto name = names->find(pid);
            if (name != names->end()) window.process = name->second;
        }
        window.title = utf8(text.data(), length);
        window.foreground = pid == foreground_pid;
        windows.push_back(std::move(window));
    }
    json apps = observe::group_apps(windows);
    return ToolResult{json{{"count", apps.size()}, {"apps", std::move(apps)}}};
}

// ---- health_report -----------------------------------------------------------

json windows_version() {
    using Fn = LONG(WINAPI*)(OSVERSIONINFOW*);
    static const Fn get = proc<Fn>(L"ntdll.dll", "RtlGetVersion");
    OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof info;
    if (get == nullptr || get(&info) != 0) throw std::runtime_error("RtlGetVersion failed");
    return {{"major", info.dwMajorVersion}, {"minor", info.dwMinorVersion},
            {"build", info.dwBuildNumber}};
}

std::string dpi_awareness() {
    using Fn = HRESULT(WINAPI*)(HANDLE, int*);
    static const Fn get = proc<Fn>(L"shcore.dll", "GetProcessDpiAwareness");
    if (get == nullptr) throw std::runtime_error("GetProcessDpiAwareness is unavailable");
    int value = 0;
    if (FAILED(get(nullptr, &value))) throw std::runtime_error("GetProcessDpiAwareness failed");
    switch (value) {
    case 0: return "unaware";
    case 1: return "system";
    case 2: return "per_monitor";
    default: return "unknown";
    }
}

bool elevated() {
    HANDLE raw = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw) == FALSE) {
        throw std::runtime_error("OpenProcessToken failed");
    }
    const Handle token(raw);
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    if (GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof elevation, &size) == FALSE) {
        throw std::runtime_error("GetTokenInformation failed");
    }
    return elevation.TokenIsElevated != 0;
}

// CUIAutomation can be created on a fresh COM apartment.
bool uia_available() {
    static constexpr GUID clsid{0xff48dba4, 0x60ef, 0x4201,
                                {0xaa, 0x87, 0x54, 0x10, 0x3e, 0xef, 0x59, 0x4e}};
    bool ok = false;
    std::thread([&ok] {
        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
            void* object = nullptr;
            ok = SUCCEEDED(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_IUnknown, &object));
            if (object != nullptr) static_cast<IUnknown*>(object)->Release();
            CoUninitialize();
        }
    }).join();
    return ok;
}

ToolResult health_report(Session& session, const json& args, const Check& check) {
    const Args a(args, {}, "struct Empty");
    (void)a;
    observe::HealthFacts facts;
    facts.stopped = session.stopped();
    const auto probe = [&](const char* name, auto&& fn) {
        if (check) check();
        try {
            fn();
        } catch (const std::exception& e) {
            facts.failures.push_back({name, e.what()});
        } catch (...) {
            facts.failures.push_back({name, "unknown error"});
        }
    };
    json report = {{"version", CPP_AUTOGUI_VERSION}};
    report["windows"] = nullptr;
    report["dpi_awareness"] = nullptr;
    report["elevated"] = nullptr;
    report["uia_available"] = nullptr;
    report["displays"] = nullptr;
    report["session"] = nullptr;
    report["screensaver"] = nullptr;
    probe("windows", [&] { report["windows"] = windows_version(); });
    probe("dpi", [&] {
        facts.dpi_awareness = dpi_awareness();
        report["dpi_awareness"] = facts.dpi_awareness;
    });
    probe("elevation", [&] {
        facts.elevated = elevated();
        report["elevated"] = *facts.elevated;
    });
    probe("uia", [&] {
        facts.uia_available = uia_available();
        report["uia_available"] = *facts.uia_available;
    });
    probe("session", [&] {
        const auto gathered = status::gather(session.gui());
        facts.session_findings = status::assess(gathered);
        if (facts.stopped) {
            // The pixel probe runs through the fail-safe, which the stop latch trips.
            std::erase_if(facts.session_findings,
                          [](const status::Finding& f) { return f.code == "capture-failed"; });
        }
        const auto number = [](const std::optional<std::uint32_t>& v) {
            return v ? json(*v) : json(nullptr);
        };
        report["session"] = {
            {"id", number(gathered.session_id)},
            {"console_id", number(gathered.console_session_id)},
            {"remote", gathered.remote},
            {"connect_state", gathered.connect_state ? json(*gathered.connect_state) : json(nullptr)},
            {"locked", gathered.locked ? json(*gathered.locked) : json(nullptr)},
            {"input_desktop", gathered.input_desktop.ok() ? json(*gathered.input_desktop.value)
                                                          : json(nullptr)},
        };
        if (gathered.displays.ok()) {
            const auto& list = *gathered.displays.value;
            json primary = nullptr;
            for (const auto& d : list) {
                if (d.primary) primary = {{"width", d.bounds.width}, {"height", d.bounds.height}};
            }
            report["displays"] = {{"count", list.size()}, {"primary", std::move(primary)}};
        }
    });
    report["stop"] = {{"stopped", facts.stopped}};
    probe("screensaver", [&] {
        auto& state = screensaver_state(session);
        const auto platform = state.platform ? state.platform : screensaver::windows_platform();
        json saver = {{"active", platform->setting(screensaver::Setting::Active) != 0},
                      {"running", platform->setting(screensaver::Setting::Running) != 0},
                      {"timeout_seconds", platform->setting(screensaver::Setting::Timeout)},
                      {"secure", platform->setting(screensaver::Setting::Secure) != 0},
                      {"paused_by_session", state.pause && state.pause->running()}};
        facts.screensaver_active = saver["active"].get<bool>();
        report["screensaver"] = std::move(saver);
    });
    report["problems"] = observe::health_problems(facts);
    report["ok"] = report["problems"].empty();
    return ToolResult{std::move(report)};
}

} // namespace

ToolResult call_cua_observe(Session& session, const std::string& name, const json& args,
                            const Check& check) {
    if (name == "zoom") return zoom(session, args, check);
    if (name == "get_window_state") return window_state(session, args, check);
    if (name == "list_apps") return list_apps(args, check);
    if (name == "health_report") return health_report(session, args, check);
    throw Error(ErrorCode::InvalidArgument, "unknown tool");
}

} // namespace cppautogui::native::parity
