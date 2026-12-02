// Tests for the window tools. Ports the unit tests of rsautogui desktop.rs
// and window_win.rs. Nothing here touches a real window: live checks only
// enumerate, and mutations run on a hidden fixture window created by this
// test. No program is launched.

#include "desktop.hpp"
#include "session.hpp"
#include "window_info.hpp"

#include <autogui/backend.hpp>
#include <autogui/dpi.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>

namespace {

using namespace cppautogui::native::parity;
using autogui::Error;
using autogui::ErrorCode;
using std::chrono::milliseconds;
using std::chrono::nanoseconds;

int failures = 0;

void check(bool ok, const char* what, int line) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL line %d: %s\n", line, what);
    }
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// True when `fn` throws autogui::Error with `code` and (optionally) a message
// containing `part`.
bool throws(const std::function<void()>& fn, ErrorCode code, const char* part = nullptr) {
    try {
        fn();
    } catch (const Error& e) {
        const bool message_ok = part == nullptr || std::string(e.what()).find(part) != std::string::npos;
        if (!message_ok) {
            std::fprintf(stderr, "  message was: %s\n", e.what());
        }
        return e.code() == code && message_ok;
    } catch (...) {
        return false;
    }
    return false;
}

// Fake time: sleeping advances the clock instantly.
struct FakeTime {
    std::chrono::steady_clock::time_point at{};
    nanoseconds slept{0};
    desktop::Timing timing() {
        desktop::Timing t;
        t.now = [this] { return at; };
        t.sleep = [this](nanoseconds d) {
            at += d;
            slept += d;
        };
        return t;
    }
};

constexpr nanoseconds kTick = milliseconds(1);
const std::function<void()> kOk = [] {};

void test_process_name_match() {
    using desktop::process_matches;
    CHECK(process_matches(R"(C:\Windows\System32\Notepad.EXE)", "notepad"));
    CHECK(process_matches("notepad.exe", "NOTEPAD.exe"));
    CHECK(!process_matches("notepad2.exe", "notepad"));
    CHECK(!process_matches("notepad.exe", ""));
    CHECK(process_matches("C:/a/Calc.exe", "  calc  "));
}

void test_filter_predicates() {
    using desktop::filter_matches;
    using desktop::WindowFilter;
    const std::optional<std::string> none;
    CHECK(filter_matches(WindowFilter{}, "Doc", none, false));
    WindowFilter titled;
    titled.titled_only = true;
    CHECK(!filter_matches(titled, "  ", none, false));
    CHECK(filter_matches(titled, " x ", none, false));
    WindowFilter fg;
    fg.foreground = true;
    CHECK(!filter_matches(fg, "A", none, false));
    CHECK(filter_matches(fg, "A", none, true));
    WindowFilter t;
    t.title = "note";
    CHECK(filter_matches(t, "My NOTES", none, false));
    CHECK(!filter_matches(t, "Other", none, false));
    WindowFilter empty_title;
    empty_title.title = "";
    CHECK(filter_matches(empty_title, "anything", none, false));
    WindowFilter unicode;
    unicode.title = "\xC3\xA4\xC3\xB6"; // lower-case a/o umlaut
    CHECK(filter_matches(unicode, "\xC3\x84\xC3\x96 Fenster", none, false));
    WindowFilter p;
    p.process = "notepad";
    CHECK(filter_matches(p, "x", std::string(R"(C:\a\notepad.exe)"), false));
    CHECK(!filter_matches(p, "x", none, false));
    CHECK(!filter_matches(p, "x", std::string("calc.exe"), false));
}

void test_wait_state_parse() {
    CHECK(desktop::parse_wait_state("Present") == desktop::WaitState::Present);
    CHECK(desktop::parse_wait_state("ABSENT") == desktop::WaitState::Absent);
    CHECK(desktop::parse_wait_state("foreground") == desktop::WaitState::Foreground);
    CHECK(throws([] { (void)desktop::parse_wait_state("gone"); }, ErrorCode::InvalidArgument,
                 "state must be present, absent or foreground"));
}

void test_poll() {
    // found after retries
    {
        FakeTime time;
        int n = 0;
        const auto out = desktop::poll<int>(
            desktop::WaitState::Present, std::chrono::seconds(5), kTick, kOk,
            [&](bool) {
                ++n;
                return n >= 3 ? std::vector<int>{1} : std::vector<int>{};
            },
            time.timing());
        CHECK(out == std::vector<int>{1});
        CHECK(n == 3);
        CHECK(time.slept == 2 * kTick);
    }
    // times out (Io), sleeping no longer than the remaining time
    {
        FakeTime time;
        int n = 0;
        CHECK(throws(
            [&] {
                (void)desktop::poll<int>(desktop::WaitState::Present, milliseconds(20),
                                         milliseconds(8), kOk,
                                         [&](bool) {
                                             ++n;
                                             return std::vector<int>{};
                                         },
                                         time.timing());
            },
            ErrorCode::Io, "timed out waiting for window state"));
        CHECK(time.slept == milliseconds(20));
        CHECK(n == 4); // t=0, 8, 16, 20
    }
    // zero timeout probes exactly once
    {
        FakeTime time;
        int n = 0;
        CHECK(throws(
            [&] {
                (void)desktop::poll<int>(desktop::WaitState::Present, nanoseconds::zero(), kTick,
                                         kOk,
                                         [&](bool) {
                                             ++n;
                                             return std::vector<int>{};
                                         },
                                         time.timing());
            },
            ErrorCode::Io));
        CHECK(n == 1);
        CHECK(time.slept == nanoseconds::zero());
    }
    // cancelled before the first probe
    {
        FakeTime time;
        int probes = 0;
        CHECK(throws(
            [&] {
                (void)desktop::poll<int>(
                    desktop::WaitState::Present, std::chrono::seconds(5), kTick,
                    [] { throw Error(ErrorCode::Cancelled, "cancelled"); },
                    [&](bool) {
                        ++probes;
                        return std::vector<int>{1};
                    },
                    time.timing());
            },
            ErrorCode::Cancelled, "cancelled"));
        CHECK(probes == 0);
    }
    // absent waits for an empty result and never asks for foreground
    {
        FakeTime time;
        int n = 0;
        const auto out = desktop::poll<int>(
            desktop::WaitState::Absent, std::chrono::seconds(5), kTick, kOk,
            [&](bool fg) {
                CHECK(!fg);
                ++n;
                return n < 2 ? std::vector<int>{1} : std::vector<int>{};
            },
            time.timing());
        CHECK(out.empty());
        bool saw = false;
        (void)desktop::poll<int>(desktop::WaitState::Foreground, std::chrono::seconds(1), kTick,
                                 kOk,
                                 [&](bool fg) {
                                     saw = fg;
                                     return std::vector<int>{1};
                                 },
                                 time.timing());
        CHECK(saw);
    }
    // an empty check callback is allowed
    {
        FakeTime time;
        const auto out = desktop::poll<int>(desktop::WaitState::Present, std::chrono::seconds(1),
                                            kTick, std::function<void()>{},
                                            [](bool) { return std::vector<int>{7}; }, time.timing());
        CHECK(out == std::vector<int>{7});
    }
}

desktop::Launch launch_of(const std::string& path) { return desktop::Launch{path, {}, std::nullopt}; }

void test_launch_validation() {
    using desktop::validate;
    CHECK(throws([] { validate(launch_of("")); }, ErrorCode::InvalidArgument,
                 "path must be a non-empty string"));
    CHECK(throws([] { validate(launch_of("notepad.exe")); }, ErrorCode::InvalidArgument,
                 "path must be absolute"));
    for (const char* p : {R"(\\server\share\x.exe)", R"(\\?\C:\Windows\notepad.exe)",
                          R"(\\.\C:\Windows\notepad.exe)", R"(C:\Windows\win.ini:x.exe)",
                          R"(\Windows\notepad.exe)"}) {
        bool ok = false;
        try {
            validate(launch_of(p));
        } catch (const Error& e) {
            const std::string m = e.what();
            ok = e.code() == ErrorCode::InvalidArgument &&
                 (m.find("local drive") != std::string::npos || m.find("absolute") != std::string::npos);
        }
        if (!ok) {
            std::fprintf(stderr, "  path: %s\n", p);
        }
        CHECK(ok);
    }
    CHECK(desktop::local_drive_path(R"(C:\Windows\notepad.exe)"));
    CHECK(desktop::local_drive_path("d:/tools/app.EXE"));
    CHECK(!desktop::local_drive_path(R"(C:\)"));
    const std::filesystem::path dir = std::filesystem::temp_directory_path();
    for (const char* ext : {"cmd", "bat", "ps1", "lnk"}) {
        const std::string p = (dir / (std::string("x.") + ext)).string();
        CHECK(throws([&] { validate(launch_of(p)); }, ErrorCode::InvalidArgument,
                     "only .exe files may be launched"));
    }
    const std::string missing = (dir / "autogui-definitely-missing.exe").string();
    CHECK(throws([&] { validate(launch_of(missing)); }, ErrorCode::InvalidArgument,
                 "executable does not exist"));
    desktop::Launch many = launch_of(missing);
    many.args.assign(33, "a");
    CHECK(throws([&] { validate(many); }, ErrorCode::InvalidArgument, "at most 32 arguments"));
    // NUL in an argument is rejected before the existence check
    desktop::Launch nul = launch_of(missing);
    nul.args = {std::string("a\0b", 3)};
    CHECK(throws([&] { validate(nul); }, ErrorCode::InvalidArgument,
                 "arguments must not contain NUL"));
    // cwd rule, using a real existing .exe only for validation (never started)
    const std::string exe = R"(C:\Windows\System32\notepad.exe)";
    if (std::filesystem::is_regular_file(exe)) {
        desktop::Launch ok = launch_of(exe);
        CHECK(throws([&] { validate(desktop::Launch{exe, {}, std::string("relative")}); },
                     ErrorCode::InvalidArgument, "cwd must be an existing absolute directory"));
        CHECK(throws([&] { validate(desktop::Launch{exe, {}, std::string(R"(C:\no\such\dir)")}); },
                     ErrorCode::InvalidArgument, "cwd must be an existing absolute directory"));
        validate(ok); // valid request passes validation
        ok.cwd = dir.string();
        validate(ok);
    }
}

void test_launch_disabled_without_gate() {
    // The gate is checked first, so even a perfectly valid request is refused
    // and nothing is ever started.
    CHECK(throws([] { (void)desktop::launch_with(launch_of(R"(C:\Windows\notepad.exe)"), false); },
                 ErrorCode::PermissionDenied, "AUTOGUI_ALLOW_LAUNCH"));
    CHECK(throws([] { (void)desktop::launch_with(launch_of("not even absolute"), false); },
                 ErrorCode::PermissionDenied, "app_launch disabled; set AUTOGUI_ALLOW_LAUNCH=1"));
}

void test_lookup_fails_softly() {
    CHECK(!process_info(0).has_value());
    CHECK(!class_name(0).has_value());
    CHECK(!process_info(0x7fffff).has_value());
}

// ---- tools through a Session stub --------------------------------------------

struct Fixture {
    autogui::AutoGui gui{std::make_unique<autogui::FakeBackend>(1920, 1080),
                         autogui::Settings::for_screen(1920, 1080)};
    autogui::stop::StopLatch stop;
    Session session{gui, stop};

    bool rejects(const char* tool, const json& args, ErrorCode code = ErrorCode::InvalidArgument,
                 const char* part = nullptr) {
        return throws([&] { (void)call_window(session, tool, args, kOk); }, code, part);
    }
};

void test_argument_rejection() {
    Fixture f;
    CHECK(f.rejects("window_wait", {{"title", "x"}, {"state", "gone"}}));
    CHECK(f.rejects("window_wait", {{"title", "x"}, {"state", "present"}, {"timeout", 31}},
                    ErrorCode::InvalidArgument, "timeout must be 0..30 seconds"));
    CHECK(f.rejects("window_wait", {{"title", "x"}, {"state", "present"}, {"timeout", -0.5}}));
    CHECK(f.rejects("window_wait", {{"state", "present"}}, ErrorCode::InvalidArgument,
                    "window_wait needs title or process"));
    CHECK(f.rejects("window_wait", {{"title", ""}, {"process", ""}, {"state", "absent"}}));
    CHECK(f.rejects("window_wait", {{"title", "x"}}, ErrorCode::InvalidArgument,
                    "missing field `state`"));
    CHECK(f.rejects("window_wait", {{"title", "x"}, {"state", "present"}, {"extra", 1}},
                    ErrorCode::InvalidArgument, "invalid tool arguments: unknown field `extra`"));
    CHECK(f.rejects("windows_list", {{"bogus", 1}}, ErrorCode::InvalidArgument,
                    "invalid tool arguments: unknown field `bogus`"));
    CHECK(f.rejects("windows_list", {{"process", std::string(261, 'x')}}, ErrorCode::InvalidArgument,
                    "title/process filter is too long"));
    CHECK(f.rejects("windows_list", {{"title", std::string(257, 'x')}}, ErrorCode::InvalidArgument,
                    "title/process filter is too long"));
    CHECK(f.rejects("windows_list", {{"foreground", "yes"}}));
    CHECK(f.rejects("windows_list", json::array()));
    CHECK(f.rejects("app_launch", {{"path", "C:\\x.exe"}, {"timeout", -1}}));
    CHECK(f.rejects("app_launch", {{"path", "C:\\x.exe"}, {"wait_title", " "}},
                    ErrorCode::InvalidArgument, "wait_title must not be empty"));
    CHECK(f.rejects("app_launch", {{"path", "C:\\x.exe"}, {"args", "not-an-array"}}));
    CHECK(f.rejects("app_launch", {{"path", "C:\\x.exe"}, {"args", json::array({1})}}));
    CHECK(f.rejects("app_launch", json::object(), ErrorCode::InvalidArgument,
                    "missing field `path`"));
    CHECK(f.rejects("window_control", {{"target", "w1-0"}, {"action", "move"}, {"x", 1}},
                    ErrorCode::InvalidArgument, "y required"));
    CHECK(f.rejects("window_control", {{"target", "w1-0"}, {"action", "move"}, {"y", 1}},
                    ErrorCode::InvalidArgument, "x required"));
    CHECK(f.rejects("window_control", {{"target", "w1-0"}, {"action", "resize"}, {"width", 5}},
                    ErrorCode::InvalidArgument, "height required"));
    CHECK(f.rejects("window_control", {{"target", "w1-0"}, {"action", "resize"}, {"height", 5}},
                    ErrorCode::InvalidArgument, "width required"));
    CHECK(f.rejects("window_control",
                    {{"target", "w1-0"}, {"action", "move"}, {"x", 1}, {"y", 1}, {"width", 4}},
                    ErrorCode::InvalidArgument, "coordinates do not match action"));
    CHECK(f.rejects("window_control", {{"target", "w1-0"}, {"action", "restore"}, {"x", 1}},
                    ErrorCode::InvalidArgument, "coordinates do not match action"));
    CHECK(f.rejects("window_control", {{"target", "w1-0"}, {"action", "move"}, {"x", 1.5}, {"y", 1}}));
    CHECK(f.rejects("window_control", {{"target", "w1-0"}, {"action", "move"}, {"x", 4000000000LL}, {"y", 1}}));
    CHECK(f.rejects("window_control", {{"action", "inspect"}}, ErrorCode::InvalidArgument,
                    "missing field `target`"));
    // valid arguments, target never listed
    CHECK(f.rejects("window_control", {{"target", "w9-9"}, {"action", "close"}},
                    ErrorCode::InvalidArgument, "unknown/stale target; call windows_list again"));
    CHECK(f.rejects("window_to_display", {{"target", "w1-0"}, {"display", "d1-0"}},
                    ErrorCode::InvalidArgument, "unknown/stale display"));
    CHECK(f.rejects("window_to_display", {{"target", "w1-0"}}, ErrorCode::InvalidArgument,
                    "missing field `display`"));
    CHECK(f.rejects("window_to_display", {{"target", "w1-0"}, {"display", "d1-0"}, {"x", 1}}));
    CHECK(f.rejects("nope", json::object()));
}

void test_app_launch_gate() {
    // A relative path can never start anything: refused by the gate, or (when
    // the gate is open) by validation.
    Fixture f;
    const json args = {{"path", "notepad.exe"}};
    if (desktop::launch_allowed()) {
        CHECK(f.rejects("app_launch", args, ErrorCode::InvalidArgument, "path must be absolute"));
    } else {
        CHECK(f.rejects("app_launch", args, ErrorCode::PermissionDenied, "AUTOGUI_ALLOW_LAUNCH"));
    }
}

void test_cancellation_before_backend() {
    Fixture f;
    const Check cancelled = [] { throw Error(ErrorCode::Cancelled, "cancelled"); };
    CHECK(throws([&] { (void)call_window(f.session, "windows_list", {{"title", "x"}}, cancelled); },
                 ErrorCode::Cancelled));
    CHECK(throws([&] { (void)call_window(f.session, "app_launch", {{"path", "C:\\x.exe"}}, cancelled); },
                 ErrorCode::Cancelled));
}

// ---- live read-only checks ----------------------------------------------------

void test_live_enumeration() {
    Fixture f;
    const ToolResult all = call_window(f.session, "windows_list", json::object(), kOk);
    CHECK(all.data.contains("windows") && all.data["windows"].is_array());
    CHECK(all.data["coordinates"] == "windows desktop physical pixels; origin at primary top-left");
    CHECK(all.data["windows"].size() <= 512);
    for (const json& w : all.data["windows"]) {
        for (const char* key : {"hwnd", "title", "rect", "active", "minimized", "maximized", "pid",
                                "class", "target"}) {
            CHECK(w.contains(key));
        }
        CHECK(w["target"].get<std::string>().rfind("w1-", 0) == 0);
        CHECK(w["rect"]["width"].get<int>() > 0);
    }
    // foreground filter returns at most the active window
    const ToolResult fg = call_window(f.session, "windows_list", {{"foreground", true}}, kOk);
    CHECK(fg.data["windows"].size() <= 1);
    // process filter that matches nothing
    const ToolResult none = call_window(f.session, "windows_list",
                                        {{"process", "definitely-not-a-process"}}, kOk);
    CHECK(none.data["windows"].empty());
    // generations advance
    const ToolResult again = call_window(f.session, "windows_list", json::object(), kOk);
    for (const json& w : again.data["windows"]) {
        CHECK(w["target"].get<std::string>().rfind("w4-", 0) == 0);
    }
    // inspect and unknown action on a listed window change nothing
    if (!again.data["windows"].empty()) {
        const std::string target = again.data["windows"][0]["target"];
        const ToolResult info = call_window(f.session, "window_control",
                                            {{"target", target}, {"action", "inspect"}}, kOk);
        CHECK(info.data.contains("hwnd") && info.data.contains("title"));
        CHECK(f.rejects("window_control", {{"target", target}, {"action", "explode"}},
                        ErrorCode::InvalidArgument, "unknown window action"));
    }
    // window_wait on a title nobody has, zero timeout: times out at once (Io)
    CHECK(f.rejects("window_wait",
                    {{"title", "zz-no-such-window-title-zz"}, {"state", "present"}, {"timeout", 0}},
                    ErrorCode::Io, "timed out waiting for window state"));
    // absent succeeds immediately with no windows
    const ToolResult gone = call_window(
        f.session, "window_wait",
        {{"title", "zz-no-such-window-title-zz"}, {"state", "absent"}, {"timeout", 0}}, kOk);
    CHECK(gone.data["windows"].empty() && gone.data["state"] == "absent" &&
          gone.data.contains("elapsed_ms"));
}

void test_info_and_lookup_on_active_window() {
    const auto active = autogui::Window::active_window();
    if (!active) {
        return;
    }
    const json info = window_info(*active);
    CHECK(info["hwnd"] == std::to_string(active->hwnd()));
    CHECK(info["title"] == active->title());
    const auto process = process_info(active->hwnd());
    if (process) {
        CHECK(process->first == active->process_id());
        CHECK(!process->second.empty());
    }
    const auto cls = class_name(active->hwnd());
    if (cls) {
        CHECK(!cls->empty());
    }
}

// ---- hidden fixture window ----------------------------------------------------

struct OwnedWindow {
    HWND hwnd;
    explicit OwnedWindow(HWND h) : hwnd(h) {}
    OwnedWindow(const OwnedWindow&) = delete;
    OwnedWindow& operator=(const OwnedWindow&) = delete;
    ~OwnedWindow() {
        if (hwnd != nullptr) {
            DestroyWindow(hwnd);
        }
    }
    void destroy() {
        DestroyWindow(hwnd);
        hwnd = nullptr;
    }
};

void test_fixture_window() {
    const autogui::DpiGuard dpi;
    HWND native = CreateWindowExW(0, L"STATIC", L"AutoGui hidden fixture \u00e4", WS_OVERLAPPED, 40,
                                  50, 320, 200, nullptr, nullptr, nullptr, nullptr);
    CHECK(native != nullptr);
    if (native == nullptr) {
        return;
    }
    OwnedWindow owned(native);
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(native, &pid);
    autogui::WindowSettings quiet;
    quiet.pause = milliseconds(0);
    quiet.failsafe = false;
    quiet.stop_key = false;
    const autogui::Window window(reinterpret_cast<std::intptr_t>(native), pid, tid, quiet);

    CHECK(window.title() == "AutoGui hidden fixture \xC3\xA4");
    CHECK(window.box_rect() == (autogui::Rect{40, 50, 320, 200}));
    const json info = window_info(window);
    CHECK(info["title"] == "AutoGui hidden fixture \xC3\xA4");
    CHECK(info["rect"]["width"] == 320 && info["rect"]["left"] == 40);
    CHECK(info["active"] == false && info["minimized"] == false && info["maximized"] == false);
    CHECK(process_info(window.hwnd()).has_value());
    CHECK(desktop::to_lowercase(class_name(window.hwnd()).value_or("")) == "static");

    // identity mismatch behaves as a vanished window
    const autogui::Window wrong(window.hwnd(), pid + 1, tid, quiet);
    CHECK(throws([&] { desktop::apply_action(wrong, quiet, "close", std::nullopt); },
                 ErrorCode::WindowNotFound));

    // move and resize on the hidden fixture (no visible window is touched)
    desktop::apply_action(window, quiet, "move", std::make_pair(100, 120));
    CHECK(window.box_rect().left == 100 && window.box_rect().top == 120);
    desktop::apply_action(window, quiet, "resize", std::make_pair(300, 210));
    CHECK(window.box_rect().width == 300 && window.box_rect().height == 210);
    CHECK(throws([&] { desktop::apply_action(window, quiet, "resize", std::make_pair(0, 5)); },
                 ErrorCode::InvalidArgument, "window width and height must be positive"));
    CHECK(throws([&] { desktop::apply_action(window, quiet, "move", std::nullopt); },
                 ErrorCode::InvalidArgument, "move/resize require two integers"));
    CHECK(throws([&] { desktop::apply_action(window, quiet, "restore", std::make_pair(1, 2)); },
                 ErrorCode::InvalidArgument, "only move/resize accept coordinates"));
    CHECK(throws([&] { desktop::apply_action(window, quiet, "explode", std::nullopt); },
                 ErrorCode::InvalidArgument, "unknown window action"));
    desktop::apply_action(window, quiet, "inspect", std::nullopt);

    // window_to_display placement maths on a synthetic display rectangle
    int validations = 0;
    const std::function<void()> count = [&] { ++validations; };
    desktop::move_window_into(window, quiet, autogui::Rect{-1920, 100, 1920, 1080}, count, kOk);
    CHECK(window.box_rect().left == -1920 + 16 && window.box_rect().top == 100 + 16);
    CHECK(window.box_rect().width == 300 && window.box_rect().height == 210);
    CHECK(validations >= 3);
    CHECK(throws([&] { desktop::move_window_into(window, quiet, autogui::Rect{0, 0, 63, 500}, kOk, kOk); },
                 ErrorCode::InvalidArgument, "display is too small for a window"));
    CHECK(throws([&] { desktop::move_window_into(window, quiet, autogui::Rect{0, 0, 500, 63}, kOk, kOk); },
                 ErrorCode::InvalidArgument, "display is too small for a window"));
    CHECK(throws(
        [&] {
            desktop::move_window_into(window, quiet, autogui::Rect{2147483640, 0, 500, 500}, kOk, kOk);
        },
        ErrorCode::InvalidArgument, "display coordinate overflow"));
    CHECK(throws(
        [&] {
            desktop::move_window_into(window, quiet, autogui::Rect{0, 0, 500, 500}, [] {
                throw Error(ErrorCode::Screenshot, "selected display disconnected or changed; enumerate displays again");
            }, kOk);
        },
        ErrorCode::Screenshot));
    // a larger window is shrunk to bounds - 32
    desktop::apply_action(window, quiet, "resize", std::make_pair(900, 700));
    desktop::move_window_into(window, quiet, autogui::Rect{200, 200, 800, 600}, kOk, kOk);
    CHECK(window.box_rect().left == 216 && window.box_rect().top == 216);
    CHECK(window.box_rect().width == 768 && window.box_rect().height == 568);

    owned.destroy();
    CHECK(throws([&] { desktop::apply_action(window, quiet, "move", std::make_pair(1, 2)); },
                 ErrorCode::WindowNotFound));
    CHECK(throws([&] { (void)window_info(window); }, ErrorCode::WindowNotFound));
    CHECK(throws([&] { desktop::apply_action(window, quiet, "inspect", std::nullopt); },
                 ErrorCode::WindowNotFound));
}

} // namespace

int main() {
    test_process_name_match();
    test_filter_predicates();
    test_wait_state_parse();
    test_poll();
    test_launch_validation();
    test_launch_disabled_without_gate();
    test_lookup_fails_softly();
    test_argument_rejection();
    test_app_launch_gate();
    test_cancellation_before_backend();
    test_live_enumeration();
    test_info_and_lookup_on_active_window();
    test_fixture_window();
    if (failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("window_test: all checks passed");
    return 0;
}
