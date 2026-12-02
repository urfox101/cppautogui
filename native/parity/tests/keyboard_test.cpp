// Tests for the keyboard and status tools. Ports the unit tests of rsautogui
// mcp/input.rs (Unicode batching, sliced sleep), mcp/session.rs
// (hotkey_validates_keys_and_presses_before_focus, readiness queries),
// src/keys.rs and commands/session.rs (assess). Nothing here presses a key,
// moves the cursor or changes focus: the Session runs on a recording fake
// backend whose event log must stay empty, and the only live calls read the
// session, displays and cursor.

#include "keyboard_tools.hpp"
#include "status_tools.hpp"

#include "errors.hpp"
#include "pointer_tools.hpp"
#include "session.hpp"

#include <autogui/backend.hpp>
#include <autogui/error.hpp>
#include <autogui/keys.hpp>
#include <autogui/stop.hpp>

#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace cppautogui::native::parity;
using autogui::Error;
using autogui::ErrorCode;
using std::chrono::milliseconds;

int failures = 0;

void check(bool ok, const char* what, int line) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL line %d: %s\n", line, what);
    }
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// True when `fn` throws autogui::Error with `code` and a message containing
// `part` (when given).
bool throws(const std::function<void()>& fn, ErrorCode code, const char* part = nullptr) {
    try {
        fn();
    } catch (const Error& e) {
        const bool message_ok =
            part == nullptr || std::string(e.what()).find(part) != std::string::npos;
        if (!message_ok) {
            std::fprintf(stderr, "  message was: %s\n", e.what());
        }
        return e.code() == code && message_ok;
    } catch (const std::invalid_argument& e) {
        // The typed marker for arguments that failed to decode.
        const bool message_ok =
            part == nullptr || std::string(e.what()).find(part) != std::string::npos;
        if (!message_ok) {
            std::fprintf(stderr, "  message was: %s\n", e.what());
        }
        return code == ErrorCode::InvalidArgument && message_ok;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "  unexpected exception: %s\n", e.what());
        return false;
    }
    return false;
}

// Records every backend call; the tests assert the log stays empty.
class RecordingBackend final : public autogui::Backend {
  public:
    struct Log {
        std::mutex mutex;
        std::vector<std::string> events;
        void add(std::string e) {
            const std::lock_guard<std::mutex> lock(mutex);
            events.push_back(std::move(e));
        }
        std::size_t size() {
            const std::lock_guard<std::mutex> lock(mutex);
            return events.size();
        }
    };
    explicit RecordingBackend(std::shared_ptr<Log> log, autogui::Point pos)
        : log_(std::move(log)), pos_(pos) {}
    [[nodiscard]] autogui::Point mouse_pos() const override { return pos_; }
    void move_mouse(autogui::Point) override { log_->add("move"); }
    void button(autogui::MouseButton, bool) override { log_->add("button"); }
    void scroll(std::int32_t, std::int32_t) override { log_->add("scroll"); }
    void key(std::string_view name, bool down) override {
        log_->add(std::string("key ") + std::string(name) + (down ? " down" : " up"));
    }
    void text(std::string_view s) override { log_->add("text " + std::string(s)); }
    [[nodiscard]] autogui::Size screen_size() const override { return {1920, 1080}; }
    [[nodiscard]] autogui::Screenshot capture(std::optional<autogui::Rect>) const override {
        return autogui::Screenshot::solid(1, 1, autogui::Rgb{0, 0, 0});
    }

  private:
    std::shared_ptr<Log> log_;
    autogui::Point pos_;
};

struct Fixture {
    std::shared_ptr<RecordingBackend::Log> log = std::make_shared<RecordingBackend::Log>();
    autogui::AutoGui gui;
    autogui::stop::StopLatch stop;
    Session session;
    explicit Fixture(autogui::Point pos = {400, 300})
        : gui(std::make_unique<RecordingBackend>(log, pos), autogui::Settings::for_screen(1920, 1080)),
          session(gui, stop) {}
};

std::vector<std::string> keys(std::initializer_list<const char*> list) {
    return {list.begin(), list.end()};
}

// ---- keys.rs ---------------------------------------------------------------

void key_names_match_rust() {
    const auto norm = [](const char* name) {
        const auto r = autogui::keys::normalize(name);
        return r ? *r : std::string("<none>");
    };
    CHECK(norm("Enter") == "enter");
    CHECK(norm("esc") == "esc");
    CHECK(norm("cmd") == "meta");
    CHECK(norm("win") == "meta");
    CHECK(norm("windows") == "meta");
    CHECK(norm("super") == "meta");
    CHECK(norm("return") == "enter");
    CHECK(norm("escape") == "esc");
    CHECK(norm("control") == "ctrl");
    CHECK(norm("option") == "alt");
    CHECK(norm("pgup") == "pageup");
    CHECK(norm("pgdn") == "pagedown");
    CHECK(norm("pgdown") == "pagedown");
    CHECK(norm(" ") == "space");
    CHECK(norm("\t") == "tab");
    CHECK(norm("\n") == "enter");
    CHECK(norm("\r") == "enter");
    CHECK(norm("!") == "!");
    CHECK(norm("  A ") == "a");
    CHECK(norm("f24") == "f24");
    CHECK(norm("ctrlright") == "ctrlright");
    CHECK(norm("shiftright") == "shiftright");
    CHECK(norm("not-a-key") == "<none>");
    // Rust is_known has no *left aliases, no f25, no multi-letter names.
    for (const char* unknown : {"ctrlleft", "altleft", "shiftleft", "f25", "ab", "", "apps",
                                "menu", "numpad0"}) {
        CHECK(norm(unknown) == "<none>");
    }
}

// ---- keyboard.rs: stop chord and validation --------------------------------

void stop_chord_and_validation() {
    using namespace keyboard;
    CHECK(is_stop_chord(keys({"ctrl", "alt", "f12"})));
    CHECK(is_stop_chord(keys({"F12", "Control", "altright"})));
    CHECK(is_stop_chord(keys({"ctrlleft", "shift", "alt", "f12"})));
    CHECK(is_stop_chord(keys({" CTRL ", "Option", "f12"})));
    CHECK(is_stop_chord(keys({"\xC2\xA0" "ctrl", "altleft", "f12"}))); // Unicode trim
    CHECK(!is_stop_chord(keys({"ctrl", "f12"})));
    CHECK(!is_stop_chord(keys({"ctrl", "alt"})));
    CHECK(!is_stop_chord(keys({"alt", "f12"})));
    CHECK(!is_stop_chord(keys({"ctrl", "alt", "f11"})));
    CHECK(!is_stop_chord(keys({"meta", "alt", "f12"})));

    validate_keys(keys({"ctrl", "shift", "esc"}));
    validate_keys(keys({"ctrl", "f12"}));
    for (const auto& chord : {keys({"ctrl", "alt", "f12"}), keys({"F12", "Control", "altright"}),
                              keys({"ctrlleft", "shift", "alt", "f12"})}) {
        CHECK(throws([&] { validate_keys(chord); }, ErrorCode::InvalidArgument, "emergency stop"));
    }
    CHECK(throws([] { validate_keys(keys({"ctrl", "notakey"})); }, ErrorCode::InvalidArgument,
                 "unknown key"));
    // The stop chord wins over an unknown name only because it is checked first.
    CHECK(throws([] { validate_keys(keys({"ctrl", "alt", "f12", "bogus"})); },
                 ErrorCode::InvalidArgument, "emergency stop"));
}

void hotkey_bounds() {
    using namespace keyboard;
    CHECK(validate_hotkey(keys({"enter"}), std::nullopt) == 1U);
    CHECK(validate_hotkey(keys({"ctrl", "a"}), 50U) == 50U);
    CHECK(validate_hotkey(keys({"a", "b", "c", "d", "e", "f", "g", "h"}), 1U) == 1U);
    const char* shape = "use 1..8 canonical keys, e.g. ctrl,a or enter";
    CHECK(throws([] { (void)validate_hotkey({}, std::nullopt); }, ErrorCode::InvalidArgument, shape));
    CHECK(throws([] { (void)validate_hotkey(keys({"a", "b", "c", "d", "e", "f", "g", "h", "i"}), 1U); },
                 ErrorCode::InvalidArgument, shape));
    CHECK(throws([] { (void)validate_hotkey(keys({"ctrl", ""}), 1U); }, ErrorCode::InvalidArgument,
                 shape));
    CHECK(throws([] { (void)validate_hotkey({std::string(33, 'a')}, 1U); },
                 ErrorCode::InvalidArgument, shape));
    for (const std::uint32_t presses : {0U, 51U, 4294967295U}) {
        CHECK(throws([&] { (void)validate_hotkey(keys({"enter"}), presses); },
                     ErrorCode::InvalidArgument, "presses must be 1..50"));
    }
    // Key bounds are checked before presses, presses before key names.
    CHECK(throws([] { (void)validate_hotkey({}, 0U); }, ErrorCode::InvalidArgument, "use 1..8"));
    CHECK(throws([] { (void)validate_hotkey(keys({"notakey"}), 0U); }, ErrorCode::InvalidArgument,
                 "presses must be"));
}

void text_length_limit() {
    using namespace keyboard;
    CHECK(checked_text_length("") == 0U);
    CHECK(checked_text_length(std::string(4096, 'x')) == 4096U);
    std::string cjk;
    for (int i = 0; i < 4096; ++i) {
        cjk += "\xE4\xB8\xAD"; // counted as characters, not bytes
    }
    CHECK(checked_text_length(cjk) == 4096U);
    CHECK(throws([] { (void)checked_text_length(std::string(4097, 'x')); },
                 ErrorCode::InvalidArgument, "text exceeds 4096 characters; send smaller chunks"));
}

// ---- input.rs: Unicode batching and sliced sleep ---------------------------

std::string cycle_text(std::size_t count) {
    // "中🙂\n\té" cycled by code point.
    const std::vector<std::string> cps = {"\xE4\xB8\xAD", "\xF0\x9F\x99\x82", "\n", "\t", "\xC3\xA9"};
    std::string out;
    for (std::size_t i = 0; i < count; ++i) {
        out += cps[i % cps.size()];
    }
    return out;
}

std::size_t code_points(std::string_view s) {
    std::size_t n = 0;
    for (const char c : s) {
        n += (static_cast<unsigned char>(c) & 0xC0) != 0x80 ? 1U : 0U;
    }
    return n;
}

void unicode_batches() {
    for (const std::size_t count : {0U, 31U, 32U, 33U, 1000U}) {
        const std::string input = cycle_text(count);
        std::vector<std::string> chunks;
        type_chunks(input, [&](std::string_view part) { chunks.emplace_back(part); });
        std::string joined;
        bool small = true;
        for (const auto& c : chunks) {
            joined += c;
            small = small && code_points(c) <= 32;
        }
        CHECK(joined == input);
        CHECK(chunks.size() == (count + 31) / 32);
        CHECK(small);
    }
    // A failure on the second batch stops the rest.
    int calls = 0;
    CHECK(throws(
        [&] {
            type_chunks(std::string(1000, 'x'), [&](std::string_view) {
                if (++calls == 2) {
                    throw Error(ErrorCode::PermissionDenied, "focus lost");
                }
            });
        },
        ErrorCode::PermissionDenied, "focus lost"));
    CHECK(calls == 2);
}

void batch_order_cancel_and_focus() {
    using keyboard::type_batches;
    // check, focus, send for every batch, in that order.
    std::vector<std::string> trace;
    type_batches(
        std::string(70, 'a'), [&] { trace.emplace_back("check"); },
        [&] { trace.emplace_back("focus"); },
        [&](std::string_view c) { trace.push_back("send" + std::to_string(c.size())); });
    const std::vector<std::string> expected = {"check", "focus", "send32", "check", "focus",
                                               "send32", "check", "focus", "send6"};
    CHECK(trace == expected);

    // Cancellation raised before the third batch: two batches (64 chars) were sent.
    int checks = 0;
    std::size_t sent = 0;
    CHECK(throws(
        [&] {
            type_batches(
                std::string(1000, 'x'),
                [&] {
                    if (++checks == 3) {
                        throw Error(ErrorCode::Cancelled, "cancelled");
                    }
                },
                [] {}, [&](std::string_view c) { sent += c.size(); });
        },
        ErrorCode::Cancelled));
    CHECK(sent == 64U);

    // Focus lost before the second batch: only the first batch went out.
    int focuses = 0;
    sent = 0;
    CHECK(throws(
        [&] {
            type_batches(
                std::string(1000, 'x'), [] {},
                [&] {
                    if (++focuses == 2) {
                        throw Error(ErrorCode::PermissionDenied,
                                    "target window lost foreground focus");
                    }
                },
                [&](std::string_view c) { sent += c.size(); });
        },
        ErrorCode::PermissionDenied, "lost foreground focus"));
    CHECK(sent == 32U);

    // Empty text sends nothing and never checks.
    int touched = 0;
    type_batches("", [&] { ++touched; }, [&] { ++touched; }, [&](std::string_view) { ++touched; });
    CHECK(touched == 0);
}

void press_loop() {
    std::vector<std::string> trace;
    keyboard::press_chords(
        3, [&] { trace.emplace_back("focus"); }, [&] { trace.emplace_back("check"); },
        [&] { trace.emplace_back("send"); });
    CHECK(trace.size() == 9);
    CHECK(trace[0] == "focus" && trace[1] == "check" && trace[2] == "send");
    int sends = 0;
    CHECK(throws(
        [&] {
            keyboard::press_chords(
                50, [] {},
                [&] {
                    if (sends == 2) {
                        throw Error(ErrorCode::Stopped, "stopped");
                    }
                },
                [&] { ++sends; });
        },
        ErrorCode::Stopped));
    CHECK(sends == 2);
}

void sliced_sleep() {
    int polls = 0;
    sleep_sliced(std::chrono::nanoseconds::zero(), [&] { ++polls; });
    CHECK(polls == 1);

    polls = 0;
    const auto start = std::chrono::steady_clock::now();
    sleep_sliced(milliseconds(100), [&] { ++polls; });
    CHECK(std::chrono::steady_clock::now() - start >= milliseconds(100));
    CHECK(polls >= 8); // at most 16 ms between polls

    polls = 0;
    const auto start2 = std::chrono::steady_clock::now();
    CHECK(throws(
        [&] {
            sleep_sliced(std::chrono::seconds(5), [&] {
                if (++polls == 3) {
                    throw Error(ErrorCode::FailSafe, "fail-safe triggered at corner (0, 0)");
                }
            });
        },
        ErrorCode::FailSafe));
    CHECK(polls == 3);
    CHECK(std::chrono::steady_clock::now() - start2 < std::chrono::seconds(1));
}

// ---- tool argument rejection before any backend use -------------------------

void keyboard_arguments() {
    const Check ok = [] {};
    {
        Fixture f;
        // Rust hotkey_validates_keys_and_presses_before_focus.
        CHECK(throws(
            [&] {
                call_keyboard(f.session, "hotkey",
                              {{"target", "w1-0"}, {"keys", {"ctrl", "notakey"}}}, ok);
            },
            ErrorCode::InvalidArgument, "unknown key"));
        for (const int presses : {0, 51}) {
            CHECK(throws(
                [&] {
                    call_keyboard(f.session, "hotkey",
                                  {{"target", "w1-0"}, {"keys", {"enter"}}, {"presses", presses}},
                                  ok);
                },
                ErrorCode::InvalidArgument, "presses must be 1..50"));
        }
        // Valid keys pass validation and reach the unlisted target lookup.
        CHECK(throws(
            [&] {
                call_keyboard(f.session, "hotkey",
                              {{"target", "w1-0"}, {"keys", {"ctrl", "a"}}, {"presses", 50}}, ok);
            },
            ErrorCode::InvalidArgument, "stale target"));
        for (const auto& chord : {json::array({"ctrl", "alt", "f12"}),
                                  json::array({"F12", "Control", "altright"})}) {
            CHECK(throws(
                [&] { call_keyboard(f.session, "hotkey", {{"target", "w1-0"}, {"keys", chord}}, ok); },
                ErrorCode::InvalidArgument, "emergency stop"));
        }
        CHECK(throws(
            [&] { call_keyboard(f.session, "hotkey", {{"target", "w1-0"}, {"keys", json::array()}}, ok); },
            ErrorCode::InvalidArgument, "use 1..8 canonical keys"));
        // Decode errors.
        CHECK(throws([&] { call_keyboard(f.session, "hotkey", {{"target", "w"}}, ok); },
                     ErrorCode::InvalidArgument, "invalid tool arguments: missing field `keys`"));
        CHECK(throws([&] { call_keyboard(f.session, "hotkey", {{"keys", {"a"}}}, ok); },
                     ErrorCode::InvalidArgument, "missing field `target`"));
        CHECK(throws(
            [&] { call_keyboard(f.session, "hotkey", {{"target", "w"}, {"keys", {1}}}, ok); },
            ErrorCode::InvalidArgument, "invalid type: integer `1`, expected a string"));
        CHECK(throws(
            [&] {
                call_keyboard(f.session, "hotkey",
                              {{"target", "w"}, {"keys", {"a"}}, {"presses", -1}}, ok);
            },
            ErrorCode::InvalidArgument, "invalid value: integer `-1`"));
        CHECK(throws(
            [&] { call_keyboard(f.session, "hotkey", {{"target", "w"}, {"keys", {"a"}}, {"x", 1}}, ok); },
            ErrorCode::InvalidArgument, "unknown field `x`, expected one of `target`, `keys`, `presses`"));
        CHECK(f.log->size() == 0U);
    }
    {
        Fixture f;
        // type_text: unknown field (Rust handler_returns_tool_errors_as_results), shape, limit.
        CHECK(throws(
            [&] {
                call_keyboard(f.session, "type_text",
                              {{"target", "never"}, {"text", "x"}, {"extra", 1}}, ok);
            },
            ErrorCode::InvalidArgument, "unknown field `extra`, expected `target` or `text`"));
        CHECK(throws([&] { call_keyboard(f.session, "type_text", {{"target", "w1-0"}}, ok); },
                     ErrorCode::InvalidArgument, "missing field `text`"));
        CHECK(throws([&] { call_keyboard(f.session, "type_text", {{"text", "x"}}, ok); },
                     ErrorCode::InvalidArgument, "missing field `target`"));
        CHECK(throws([&] { call_keyboard(f.session, "type_text", json::array(), ok); },
                     ErrorCode::InvalidArgument, "expected struct TypeText"));
        CHECK(throws(
            [&] { call_keyboard(f.session, "type_text", {{"target", "w1-0"}, {"text", 5}}, ok); },
            ErrorCode::InvalidArgument, "invalid type: integer `5`, expected a string"));
        CHECK(throws(
            [&] {
                call_keyboard(f.session, "type_text",
                              {{"target", "w1-0"}, {"text", std::string(4097, 'x')}}, ok);
            },
            ErrorCode::InvalidArgument, "text exceeds 4096 characters"));
        // The length limit comes before the target lookup.
        CHECK(throws(
            [&] {
                call_keyboard(f.session, "type_text",
                              {{"target", "w1-0"}, {"text", std::string(4096, 'x')}}, ok);
            },
            ErrorCode::InvalidArgument, "unknown/stale target; call windows_list again"));
        CHECK(throws([&] { call_keyboard(f.session, "bogus", json::object(), ok); },
                     ErrorCode::InvalidArgument, "unknown tool"));
        CHECK(f.log->size() == 0U);
    }
}

// ---- commands/session.rs: assess over synthetic facts ------------------------

using namespace status;

Facts healthy() {
    Facts f;
    f.session_id = 1;
    f.console_session_id = 1;
    f.remote = false;
    f.connect_state = "active";
    f.locked = false;
    f.input_desktop = Fallible<std::string>::success("Default");
    f.cursor = true;
    f.displays = Fallible<std::vector<DisplayFact>>::success(
        {DisplayFact{"\\\\.\\DISPLAY1", autogui::Rect{0, 0, 1920, 1080}, true}});
    f.capture = Probe::ok(false);
    return f;
}

std::vector<std::string> codes(const Facts& facts) {
    std::vector<std::string> out;
    for (const Finding& f : assess(facts)) {
        out.push_back(f.code);
    }
    return out;
}
using Codes = std::vector<std::string>;

void assessment() {
    CHECK(assess(healthy()).empty());
    CHECK(ready(assess(healthy())));

    {
        Facts f = healthy();
        f.displays = Fallible<std::vector<DisplayFact>>::success({});
        f.capture.reset();
        const auto findings = assess(f);
        CHECK(codes(f) == Codes{"no-active-display"});
        CHECK(findings[0].advice.find("virtual-display.ps1") != std::string::npos);
        CHECK(!ready(findings));
    }
    {
        Facts f = healthy();
        f.session_id = 0;
        f.remote = true;
        f.connect_state = "disconnected";
        CHECK((codes(f) == Codes{"service-session", "session-not-active"}));
    }
    {
        Facts f = healthy();
        f.remote = true;
        CHECK(codes(f) == Codes{"remote-session"});
        CHECK(ready(assess(f)));
    }
    {
        Facts f = healthy();
        f.session_id = 1;
        f.console_session_id = 3;
        f.remote = true;
        f.cursor = false;
        f.capture = Probe::failed("GetCursorPos");
        const auto findings = assess(f);
        CHECK(codes(f) == Codes{"remote-not-rendering"});
        CHECK(findings[0].advice.find("SuppressWhenMinimized") != std::string::npos);
        CHECK(!ready(findings));
    }
    {
        Facts locked = healthy();
        locked.locked = true;
        locked.input_desktop = Fallible<std::string>::failure("permission denied");
        locked.cursor = false;
        CHECK((codes(locked) == Codes{"locked", "cursor-unavailable"}));
        Facts saver = healthy();
        saver.input_desktop = Fallible<std::string>::success("Screen-saver");
        CHECK(codes(saver) == Codes{"screensaver-running"});
        Facts winlogon = healthy();
        winlogon.locked.reset();
        winlogon.input_desktop = Fallible<std::string>::success("Winlogon");
        CHECK(codes(winlogon) == Codes{"locked"});
        Facts unavailable = healthy();
        unavailable.input_desktop = Fallible<std::string>::failure("x");
        CHECK(codes(unavailable) == Codes{"input-desktop-unavailable"});
    }
    {
        Facts failed = healthy();
        failed.capture = Probe::failed("x");
        CHECK(codes(failed) == Codes{"capture-failed"});
        Facts blank = healthy();
        blank.capture = Probe::ok(true);
        CHECK(codes(blank) == Codes{"capture-uniform"});
        CHECK(ready(assess(blank)));
    }
    {
        Facts f = healthy();
        f.displays = Fallible<std::vector<DisplayFact>>::failure("enumeration failed");
        CHECK(codes(f) == Codes{"displays-unavailable"});
        Facts g = healthy();
        g.displays = Fallible<std::vector<DisplayFact>>::success(
            {DisplayFact{"\\\\.\\DISPLAY1", autogui::Rect{0, 0, 10, 10}, false}});
        CHECK(codes(g) == Codes{"no-primary-display"});
        CHECK(ready(assess(g)));
    }
    CHECK(uniform({7, 8, 9, 7, 8, 9}));
    CHECK(!uniform({7, 8, 9, 7, 8, 10}));
    CHECK(uniform({}));
}

void status_json() {
    Facts f = healthy();
    f.remote = true;
    f.console_session_id = 3;
    const json j = to_json(f, assess(f));
    CHECK(j["ready"] == true);
    CHECK(j["session_id"] == 1);
    CHECK(j["console_session_id"] == 3);
    CHECK(j["on_console"] == false);
    CHECK(j["remote"] == true);
    CHECK(j["connect_state"] == "active");
    CHECK(j["locked"] == false);
    CHECK(j["input_desktop"] == "Default");
    CHECK(j["cursor_access"] == true);
    CHECK(j["displays"][0]["device_name"] == "\\\\.\\DISPLAY1");
    CHECK(j["displays"][0]["primary"] == true);
    CHECK(j["displays"][0]["rect"] == (json{{"left", 0}, {"top", 0}, {"width", 1920}, {"height", 1080}}));
    CHECK(j["primary_capture_probe"] == (json{{"ok", true}, {"uniform", false}}));
    CHECK(j["findings"].size() == 1);
    CHECK(j["findings"][0]["level"] == "warning");
    CHECK(j["findings"][0]["code"] == "remote-session");
    CHECK(j["findings"][0].contains("advice"));
    CHECK(j.size() == 12);

    Facts g;
    g.input_desktop = Fallible<std::string>::failure("io: boom");
    g.displays = Fallible<std::vector<DisplayFact>>::failure("screenshot: none");
    const json k = to_json(g, assess(g));
    CHECK(k["ready"] == false);
    CHECK(k["session_id"].is_null() && k["console_session_id"].is_null());
    CHECK(k["on_console"] == false);
    CHECK(k["connect_state"].is_null() && k["locked"].is_null());
    CHECK(k["input_desktop"] == (json{{"error", "io: boom"}}));
    CHECK(k["displays"] == (json{{"error", "screenshot: none"}}));
    CHECK(k["primary_capture_probe"].is_null());
    Facts h = healthy();
    h.capture = Probe::failed("screenshot: x");
    CHECK(to_json(h, {})["primary_capture_probe"] == (json{{"ok", false}, {"error", "screenshot: x"}}));
    Facts same = healthy();
    CHECK(to_json(same, {})["on_console"] == true);
}

// ---- read-only tools ----------------------------------------------------------

void read_only_tools() {
    const Check ok = [] {};
    {
        Fixture f({123, 456});
        const ToolResult r = call_status(f.session, "cursor_position", json::object(), ok);
        CHECK(r.data == (json{{"x", 123},
                              {"y", 456},
                              {"coordinates", "windows desktop physical pixels; origin at primary top-left"}}));
        CHECK(!r.png_base64.has_value());
        // Negative coordinates on a left monitor are reported as is.
        Fixture n({-1500, -20});
        const ToolResult neg = call_status(n.session, "cursor_position", json::object(), ok);
        CHECK(neg.data["x"] == -1500 && neg.data["y"] == -20);
        CHECK(throws([&] { call_status(f.session, "cursor_position", {{"extra", true}}, ok); },
                     ErrorCode::InvalidArgument, "unknown field `extra`, there are no fields"));
        CHECK(throws([&] { call_status(f.session, "session_status", {{"extra", true}}, ok); },
                     ErrorCode::InvalidArgument, "invalid tool arguments: unknown field"));
        CHECK(throws([&] { call_status(f.session, "session_status", json::array(), ok); },
                     ErrorCode::InvalidArgument, "expected struct Empty"));
        CHECK(throws([&] { call_status(f.session, "nope", json::object(), ok); },
                     ErrorCode::InvalidArgument, "unknown tool"));
        // A cancelled check stops before any query.
        CHECK(throws(
            [&] {
                call_status(f.session, "cursor_position", json::object(),
                            [] { throw Error(ErrorCode::Cancelled, "cancelled"); });
            },
            ErrorCode::Cancelled));
        CHECK(f.log->size() == 0U);
    }
    {
        // Live, read-only: session, displays and a 64x64 pixel probe.
        Fixture f;
        const ToolResult r = call_status(f.session, "session_status", json::object(), ok);
        const json& j = r.data;
        for (const char* key :
             {"ready", "session_id", "console_session_id", "on_console", "remote", "connect_state",
              "locked", "input_desktop", "cursor_access", "displays", "primary_capture_probe",
              "findings"}) {
            CHECK(j.contains(key));
        }
        CHECK(j.size() == 12);
        CHECK(j["session_id"].is_number());
        CHECK(j["findings"].is_array());
        CHECK(j["ready"].is_boolean());
        std::printf("live session_status: %s\n", j.dump().c_str());
        CHECK(f.log->size() == 0U);
    }
}

} // namespace

int main() {
    key_names_match_rust();
    stop_chord_and_validation();
    hotkey_bounds();
    text_length_limit();
    unicode_batches();
    batch_order_cancel_and_focus();
    press_loop();
    sliced_sleep();
    keyboard_arguments();
    assessment();
    status_json();
    read_only_tools();
    if (failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("keyboard_test: all checks passed");
    return 0;
}
