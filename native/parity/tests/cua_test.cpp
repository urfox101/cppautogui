// Tests for the held-input, clipboard and recording extension tools. Nothing
// here sends real input or touches the real clipboard: the Session runs on a
// recording fake backend, held-input bookkeeping is driven through fake
// operations, and recordings go to a fresh folder under %TEMP%.

#include "cua_clipboard.hpp"
#include "cua_input.hpp"
#include "cua_recording.hpp"
#include "cua_tools.hpp"

#include "errors.hpp"
#include "pointer_tools.hpp"
#include "session.hpp"
#include "stop_release_watcher.hpp"

#include <autogui/backend.hpp>
#include <autogui/error.hpp>
#include <autogui/stop.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <thread>
#include <atomic>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace cppautogui::native::parity;
using autogui::Error;
using autogui::ErrorCode;
using autogui::MouseButton;
using nlohmann::json;

int failures = 0;

void check(bool ok, const char* what, int line) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL line %d: %s\n", line, what);
    }
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// True when `fn` throws autogui::Error with `code` (or the
// std::invalid_argument decode marker for InvalidArgument) whose message
// contains `part`.
bool throws(const std::function<void()>& fn, ErrorCode code, const char* part = nullptr) {
    const auto matches = [part](const char* what) {
        const bool ok = part == nullptr || std::string(what).find(part) != std::string::npos;
        if (!ok) {
            std::fprintf(stderr, "  message was: %s\n", what);
        }
        return ok;
    };
    try {
        fn();
    } catch (const Error& e) {
        return e.code() == code && matches(e.what());
    } catch (const std::invalid_argument& e) {
        return code == ErrorCode::InvalidArgument && matches(e.what());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "  unexpected exception: %s\n", e.what());
        return false;
    }
    return false;
}

// ---- fakes -----------------------------------------------------------------

class RecordingBackend final : public autogui::Backend {
  public:
    struct Log {
        std::mutex mutex;
        std::vector<std::string> events;
        void add(std::string e) {
            const std::lock_guard<std::mutex> lock(mutex);
            events.push_back(std::move(e));
        }
        std::vector<std::string> snapshot() {
            const std::lock_guard<std::mutex> lock(mutex);
            return events;
        }
    };
    explicit RecordingBackend(std::shared_ptr<Log> log) : log_(std::move(log)) {}
    [[nodiscard]] autogui::Point mouse_pos() const override { return {400, 300}; }
    void move_mouse(autogui::Point) override { log_->add("move"); }
    void button(MouseButton b, bool down) override {
        const char* name = b == MouseButton::Left ? "left" : b == MouseButton::Right ? "right" : "middle";
        log_->add(std::string("button ") + name + (down ? " down" : " up"));
    }
    void scroll(std::int32_t, std::int32_t) override { log_->add("scroll"); }
    void key(std::string_view name, bool down) override {
        if (!down && fail_key_release) {
            throw Error(ErrorCode::Input, "simulated key-up failure");
        }
        log_->add(std::string("key ") + std::string(name) + (down ? " down" : " up"));
    }
    void text(std::string_view) override { log_->add("text"); }
    [[nodiscard]] autogui::Size screen_size() const override { return {1920, 1080}; }
    [[nodiscard]] autogui::Screenshot capture(std::optional<autogui::Rect>) const override {
        return autogui::Screenshot::solid(1, 1, autogui::Rgb{0, 0, 0});
    }

    bool fail_key_release{false};

  private:
    std::shared_ptr<Log> log_;
};

struct Fixture {
    std::shared_ptr<RecordingBackend::Log> log = std::make_shared<RecordingBackend::Log>();
    autogui::AutoGui gui;
    autogui::stop::StopLatch stop;
    Session session;
    Fixture()
        : gui(std::make_unique<RecordingBackend>(log), autogui::Settings::for_screen(1920, 1080)),
          session(gui, stop) {}
};

// Fake input operations that log every press/release and can fail on demand.
struct FakeOps {
    std::vector<std::string> events;
    std::string fail_release; // key or button name whose release throws
    bool fail_press{false};
    cua_input::InputOps ops() {
        cua_input::InputOps o;
        o.press_key = [this](const std::string& k) {
            events.push_back("down " + k);
            if (fail_press) throw Error(ErrorCode::Stopped, "stopped");
        };
        o.release_key = [this](const std::string& k) {
            if (k == fail_release) throw Error(ErrorCode::Input, "release failed");
            events.push_back("up " + k);
        };
        o.press_button = [this](MouseButton b) {
            events.push_back(std::string("down ") + std::string(button_name(b)));
            if (fail_press) throw Error(ErrorCode::Stopped, "stopped");
        };
        o.release_button = [this](MouseButton b) {
            if (button_name(b) == fail_release) throw Error(ErrorCode::Input, "release failed");
            events.push_back(std::string("up ") + std::string(button_name(b)));
        };
        return o;
    }
};

// ---- held-input bookkeeping ------------------------------------------------

void failed_explicit_key_release_remains_retryable() {
    for (const std::string tool : {"key_up", "release_inputs"}) {
        auto log = std::make_shared<RecordingBackend::Log>();
        auto owned = std::make_unique<RecordingBackend>(log);
        RecordingBackend& backend = *owned;
        autogui::AutoGui gui(std::move(owned), autogui::Settings::for_screen(1920, 1080));
        autogui::stop::StopLatch stop;
        Session session(gui, stop);
        cua_set_release_backend(session, backend);
        cua_input::InputOps press;
        press.press_key = [&backend](const std::string& key) { backend.key(key, true); };
        for (const std::string key : {"shift", "a", "ctrl"}) {
            session.held_inputs().with([&](cua_input::HeldInputs& held) {
                held.press_key(held.check_hold(key), press);
            });
            const json args = tool == "key_up" ? json{{"key", key}} : json::object();
            backend.fail_key_release = true;
            CHECK(throws([&] { (void)session.call(tool, args); }, ErrorCode::Input));
            const auto retained = session.held_inputs().with([](cua_input::HeldInputs& held) {
                return held.keys();
            });
            CHECK(retained == std::vector<std::string>{key});
            CHECK(log->snapshot().back() == "key " + key + " down");
            backend.fail_key_release = false;
            if (!retained.empty()) {
                CHECK(session.call(tool, args).data.at("held_keys") == json::array());
                CHECK(log->snapshot().back() == "key " + key + " up");
            }
        }
    }
}

void held_key_validation() {
    cua_input::HeldInputs held;
    FakeOps fake;
    CHECK(held.check_hold("Shift") == "shift");
    CHECK(held.check_hold("control") == "ctrl");
    CHECK(throws([&] { (void)held.check_hold("notakey"); }, ErrorCode::InvalidArgument, "unknown key"));
    CHECK(throws([&] { (void)held.check_hold(""); }, ErrorCode::InvalidArgument, "1..32 bytes"));
    CHECK(throws([&] { (void)held.check_hold(std::string(33, 'a')); }, ErrorCode::InvalidArgument,
                 "1..32 bytes"));
    CHECK(throws([&] { (void)held.check_release("shift"); }, ErrorCode::InvalidArgument,
                 "not held by this connection"));

    held.press_key(held.check_hold("ctrl"), fake.ops());
    CHECK(throws([&] { (void)held.check_hold("control"); }, ErrorCode::InvalidArgument,
                 "already held"));
    held.press_key(held.check_hold("alt"), fake.ops());
    // f12 would complete the emergency stop chord.
    CHECK(throws([&] { (void)held.check_hold("f12"); }, ErrorCode::InvalidArgument,
                 "emergency stop"));
    for (const char* key : {"a", "b", "c", "d", "e", "f"}) {
        held.press_key(held.check_hold(key), fake.ops());
    }
    CHECK(held.keys().size() == cua_input::kMaxHeldKeys);
    CHECK(throws([&] { (void)held.check_hold("g"); }, ErrorCode::InvalidArgument, "at most 8"));
    CHECK(held.check_release("Control") == "ctrl");
    held.release_key("ctrl", fake.ops());
    CHECK(held.keys().size() == 7U);
    CHECK(fake.events.back() == "up ctrl");
}

void held_button_validation() {
    cua_input::HeldInputs held;
    FakeOps fake;
    CHECK(throws([&] { held.check_unpress(MouseButton::Left); }, ErrorCode::InvalidArgument,
                 "not held"));
    held.check_press(MouseButton::Left);
    held.press_button(MouseButton::Left, fake.ops());
    CHECK(throws([&] { held.check_press(MouseButton::Left); }, ErrorCode::InvalidArgument,
                 "already held"));
    held.check_unpress(MouseButton::Left);
    CHECK(held.held_json() == json({{"held_keys", json::array()}, {"held_buttons", {"left"}}}));
    CHECK(held.holds(MouseButton::Left));
    CHECK(!held.holds(MouseButton::Middle));
}

void press_failure_releases() {
    cua_input::HeldInputs held;
    FakeOps fake;
    fake.fail_press = true;
    CHECK(throws([&] { held.press_key("shift", fake.ops()); }, ErrorCode::Stopped));
    CHECK(throws([&] { held.press_button(MouseButton::Right, fake.ops()); }, ErrorCode::Stopped));
    CHECK(held.empty());
    CHECK((fake.events ==
           std::vector<std::string>{"down shift", "up shift", "down right", "up right"}));
}

void release_all_order_and_failures() {
    cua_input::HeldInputs held;
    FakeOps fake;
    held.press_key("shift", fake.ops());
    held.press_key("ctrl", fake.ops());
    held.press_button(MouseButton::Left, fake.ops());
    held.press_button(MouseButton::Middle, fake.ops());
    fake.events.clear();
    fake.fail_release = "ctrl";
    const auto released = held.release_all(fake.ops());
    // Buttons first, then keys in reverse press order; a failed release stays held.
    CHECK((fake.events == std::vector<std::string>{"up left", "up middle", "up shift"}));
    CHECK((released.buttons == std::vector<std::string>{"left", "middle"}));
    CHECK((released.keys == std::vector<std::string>{"shift"}));
    CHECK((held.keys() == std::vector<std::string>{"ctrl"}));
    fake.fail_release.clear();
    (void)held.release_all(fake.ops());
    CHECK(held.empty());
}

// ---- input tools through the Session ---------------------------------------

void input_tool_arguments() {
    Fixture f;
    auto& s = f.session;
    CHECK(throws([&] { (void)s.call("key_down", json{{"key", "shift"}}); },
                 ErrorCode::InvalidArgument, "missing field `target`"));
    CHECK(throws([&] { (void)s.call("key_down", json{{"key", "shift"}, {"target", "w1-0"}, {"x", 1}}); },
                 ErrorCode::InvalidArgument, "unknown field `x`"));
    CHECK(throws([&] { (void)s.call("key_down", json{{"key", "bogus"}, {"target", "w1-0"}}); },
                 ErrorCode::InvalidArgument, "unknown key"));
    CHECK(throws([&] { (void)s.call("key_down", json{{"key", "shift"}, {"target", "w9-9"}}); },
                 ErrorCode::InvalidArgument, "unknown/stale target"));
    CHECK(throws([&] { (void)s.call("key_up", json{{"key", "shift"}}); },
                 ErrorCode::InvalidArgument, "not held"));
    CHECK(throws([&] { (void)s.call("mouse_down", json{{"button", "side"}}); },
                 ErrorCode::InvalidArgument, "left, right or middle"));
    // Coordinates are all-or-none.
    for (const json& partial : {json{{"x", 1}}, json{{"capture_id", "c1"}, {"x", 1}, {"y", 2}},
                                json{{"capture_id", "c1"}, {"x", 1}, {"y", 2}, {"target", "w1-0"},
                                     {"display", "d1-0"}},
                                json{{"target", "w1-0"}}}) {
        CHECK(throws([&] { (void)s.call("mouse_down", partial); }, ErrorCode::InvalidArgument,
                     "exactly one of target or display"));
    }
    // A full set without a capture fails before any input.
    CHECK(throws([&] {
              (void)s.call("mouse_down",
                           json{{"capture_id", "c1"}, {"x", 1}, {"y", 2}, {"target", "w1-0"}});
          },
          ErrorCode::InvalidArgument, "no unused capture"));
    CHECK(throws([&] { (void)s.call("release_inputs", json{{"all", true}}); },
                 ErrorCode::InvalidArgument, "unknown field"));
    CHECK(f.log->snapshot().empty());
}

void mouse_hold_and_release() {
    Fixture f;
    auto& s = f.session;
    auto down = s.call("mouse_down", json::object());
    CHECK(down.data.at("pressed") == true);
    CHECK(down.data.at("held_buttons") == json({"left"}));
    CHECK(throws([&] { (void)s.call("mouse_down", json{{"button", "left"}}); },
                 ErrorCode::InvalidArgument, "already held"));
    (void)s.call("mouse_down", json{{"button", "right"}});
    auto up = s.call("mouse_up", json{{"button", "left"}});
    CHECK(up.data.at("released") == true);
    CHECK(up.data.at("held_buttons") == json({"right"}));
    CHECK(throws([&] { (void)s.call("mouse_up", json{{"button", "middle"}}); },
                 ErrorCode::InvalidArgument, "not held"));
    auto all = s.call("release_inputs", json::object());
    CHECK(all.data.at("released_buttons") == json({"right"}));
    CHECK(all.data.at("held_buttons") == json::array());
    CHECK((f.log->snapshot() == std::vector<std::string>{"button left down", "button right down",
                                                        "button left up", "button right up"}));
}

void stop_releases_held_inputs() {
    Fixture f;
    (void)f.session.call("mouse_down", json{{"button", "middle"}});
    f.stop.trip();
    // Input tools are refused after the chord, and held input is released.
    CHECK(throws([&] { (void)f.session.call("mouse_down", json::object()); }, ErrorCode::Stopped));
    CHECK(f.log->snapshot().back() == "button middle up");
    // Releases still run after the stop chord.
    CHECK(f.session.call("release_inputs", json::object()).data.at("held_buttons") == json::array());
    CHECK(throws([&] { (void)f.session.call("mouse_up", json::object()); },
                 ErrorCode::InvalidArgument, "not held"));
}

void session_end_releases_held_inputs() {
    auto log = std::make_shared<RecordingBackend::Log>();
    {
        autogui::AutoGui gui(std::make_unique<RecordingBackend>(log),
                             autogui::Settings::for_screen(1920, 1080));
        autogui::stop::StopLatch stop;
        Session session(gui, stop);
        (void)session.call("mouse_down", json{{"button", "right"}});
    }
    CHECK((log->snapshot() == std::vector<std::string>{"button right down", "button right up"}));
}

// ---- clipboard -------------------------------------------------------------

void clipboard_validation() {
    using namespace cua_clipboard;
    CHECK(validate_text("") == 0U);
    CHECK(validate_text("a\xE4\xB8\xAD\xF0\x9F\x99\x82") == 3U);
    CHECK(validate_text(std::string(kMaxClipboardChars, 'x')) == kMaxClipboardChars);
    CHECK(throws([] { (void)validate_text(std::string(kMaxClipboardChars + 1, 'x')); },
                 ErrorCode::InvalidArgument, "100000"));
    CHECK(throws([] { (void)validate_text(std::string("a\0b", 3)); }, ErrorCode::InvalidArgument,
                 "NUL"));
    CHECK(throws([] { (void)validate_text("\xFF\xFE"); }, ErrorCode::InvalidArgument, "UTF-8"));
    const std::string mixed = "a\xE4\xB8\xAD\xF0\x9F\x99\x82\r\n";
    CHECK(to_utf8(to_utf16(mixed)) == mixed);
    CHECK(to_utf16("\xF0\x9F\x99\x82").size() == 2U); // surrogate pair

    CHECK(read_result(Contents{Contents::Format::Empty}) ==
          json({{"text", nullptr}, {"format", "empty"}, {"length", 0}, {"truncated", false}}));
    CHECK(read_result(Contents{Contents::Format::NonText}).at("format") == "non_text");
    const auto text = read_result(Contents{Contents::Format::Text, std::string("\xE4\xB8\xAD!")});
    CHECK(text == json({{"text", "\xE4\xB8\xAD!"}, {"format", "text"}, {"length", 2}, {"truncated", false}}));
    std::string big;
    for (std::size_t i = 0; i < kMaxClipboardChars + 5; ++i) {
        big += "\xE4\xB8\xAD";
    }
    const auto cut = read_result(Contents{Contents::Format::Text, big});
    CHECK(cut.at("truncated") == true);
    CHECK(cut.at("length") == kMaxClipboardChars + 5);
    CHECK(cut.at("text").get<std::string>().size() == kMaxClipboardChars * 3);
}

void clipboard_arguments() {
    Fixture f;
    // Rejected before the clipboard is opened; the text is never echoed.
    CHECK(throws([&] { (void)f.session.call("clipboard_write", json::object()); },
                 ErrorCode::InvalidArgument, "missing field `text`"));
    try {
        (void)f.session.call("clipboard_write", json{{"text", "top-secret"}, {"extra", 1}});
        CHECK(false);
    } catch (const std::exception& e) {
        CHECK(std::string(e.what()).find("top-secret") == std::string::npos);
    }
    CHECK(throws([&] { (void)f.session.call("clipboard_write", json{{"text", std::string("x\0y", 3)}}); },
                 ErrorCode::InvalidArgument, "NUL"));
    CHECK(throws([&] { (void)f.session.call("clipboard_read", json{{"text", "x"}}); },
                 ErrorCode::InvalidArgument, "unknown field"));
}

// ---- recording: pure helpers -----------------------------------------------

// Recorded arguments go through the action log's redact_tool_arguments.
json recorded_arguments(const std::string& tool, const json& args,
                        const json* fallback = nullptr) {
    cua_recording::Entry entry;
    entry.tool = tool;
    entry.arguments = args;
    return cua_recording::trajectory_line(entry, fallback).at("arguments");
}

void redaction() {
    using namespace cua_recording;
    CHECK(recorded_arguments("type_text", json{{"target", "w1-0"}, {"text", "secret"}}) ==
          json({{"target", "w1-0"}, {"text", "[6 chars]"}}));
    CHECK(recorded_arguments("paste_text", json{{"target", "w1-0"}, {"text", "secret"}}).at("text") ==
          "[6 chars]");
    CHECK(recorded_arguments("clipboard_write", json{{"text", "\xE4\xB8\xAD"}}).at("text") ==
          "[1 chars]");
    CHECK(recorded_arguments("ui_set_value", json{{"target", "w1-0"}, {"text", "secret"}}) ==
          json({{"target", "w1-0"}, {"text", "[6 chars]"}}));
    CHECK(recorded_arguments("clipboard_write", json{{"text", 5}}).at("text") == nullptr);
    CHECK(recorded_arguments("key_down", json{{"target", "w1-0"}, {"key", "shift"}}) ==
          json({{"target", "w1-0"}, {"key", "shift"}}));
    CHECK(recorded_arguments("hotkey", json{{"target", "w1-0"}, {"keys", {"ctrl", "a"}}}) ==
          json({{"target", "w1-0"}, {"keys", {"ctrl", "a"}}}));
    // Unknown fields and unknown tools never reach the trajectory.
    CHECK(recorded_arguments("type_text", json{{"text", "secret"}, {"secret_key", "secret"}}) ==
          json({{"text", "[6 chars]"}}));
    CHECK(recorded_arguments("no_such_tool", json{{"text", "secret"}}) == json::object());
    CHECK(recorded_arguments("type_text", json("secret")) == json::object());
    // Nested run steps are redacted too.
    const json run{{"steps",
                    {{{"tool", "type_text"}, {"arguments", {{"target", "w1-0"}, {"text", "secret"}}}},
                     {{"tool", "capture"}, {"arguments", {{"target", "w1-0"}}}},
                     {{"tool", "ui_set_value"}, {"arguments", {{"target", "w1-0"}, {"text", "secret"}}}}}}};
    const auto run_redacted = recorded_arguments("run", run);
    CHECK(run_redacted.dump().find("secret") == std::string::npos);
    CHECK(run_redacted.at("steps")[0].at("arguments").at("text") == "[6 chars]");
    CHECK(run_redacted.at("steps")[1] == run.at("steps")[1]);
    // Legacy-route fields come from the fallback catalog.
    const json legacy = json::array({{{"name", "capture"},
                                      {"inputSchema",
                                       {{"type", "object"},
                                        {"properties", {{"legacy_only", {{"type", "integer"}}}}}}}}});
    CHECK(recorded_arguments("capture", json{{"legacy_only", 3}}) == json::object());
    CHECK(recorded_arguments("capture", json{{"legacy_only", 3}}, &legacy) ==
          json({{"legacy_only", 3}}));

    CHECK(redact_result("clipboard_read", json{{"text", "secret"}, {"format", "text"}}) ==
          json({{"text", "[6 chars]"}, {"format", "text"}}));
    CHECK(redact_result("clipboard_read", json{{"text", nullptr}, {"format", "empty"}}).at("text") ==
          nullptr);
}

void trimming() {
    using namespace cua_recording;
    CHECK(trim_large(json("short")) == json("short"));
    std::string longer(kMaxRecordedStringBytes - 1, 'x');
    longer += "\xE4\xB8\xAD\xE4\xB8\xAD"; // a multi-byte char spans the cut
    const auto cut = trim_large(json(longer)).get<std::string>();
    CHECK(cut.rfind(std::string(kMaxRecordedStringBytes - 1, 'x') + "...[trimmed 6 bytes]", 0) == 0);
    json items = json::array();
    for (std::size_t i = 0; i < kMaxRecordedItems + 3; ++i) {
        items.push_back(i);
    }
    const auto trimmed = trim_large(json{{"nested", {{"items", items}}}});
    CHECK(trimmed.at("nested").at("items").size() == kMaxRecordedItems + 1);
    CHECK(trimmed.at("nested").at("items").back() == json({{"trimmed_items", 3}}));
}

void time_and_base64() {
    using namespace cua_recording;
    using namespace std::chrono;
    const system_clock::time_point t{seconds{1'796'552'430} + milliseconds{7}};
    CHECK(iso8601_utc(t) == "2026-12-06T10:20:30.007Z");
    CHECK(folder_stamp(t) == "20261206T102030Z");
    CHECK((decode_base64("aGVsbG8=") == std::vector<std::uint8_t>{'h', 'e', 'l', 'l', 'o'}));
    CHECK((decode_base64("aGVsbG8") == std::vector<std::uint8_t>{'h', 'e', 'l', 'l', 'o'}));
    CHECK(decode_base64("")->empty());
    CHECK(!decode_base64("a$=="));
    CHECK(!decode_base64("a"));
}

void jsonl_format() {
    using namespace cua_recording;
    Entry entry;
    entry.seq = 3;
    entry.tool = "type_text";
    entry.depth = 1;
    entry.started = std::chrono::system_clock::time_point{std::chrono::seconds{1'796'552'430}};
    entry.duration = std::chrono::milliseconds{42};
    entry.ok = false;
    entry.error_code = "invalid_argument";
    entry.error_message = "invalid argument: unknown/stale target; call windows_list again";
    entry.arguments = json{{"target", "w9-9"}, {"text", "hunter2\nline"}};
    const auto line = trajectory_line(entry);
    CHECK(line == json({{"seq", 3},
                        {"tool", "type_text"},
                        {"depth", 1},
                        {"started", "2026-12-06T10:20:30.000Z"},
                        {"duration_ms", 42},
                        {"ok", false},
                        {"error", {{"code", "invalid_argument"},
                                   {"message", "invalid argument: unknown/stale target; call windows_list again"}}},
                        {"arguments", {{"target", "w9-9"}, {"text", "[12 chars]"}}},
                        {"result", nullptr},
                        {"image", nullptr}}));
    const auto text = trajectory_text(entry);
    CHECK(text.back() == '\n');
    CHECK(text.find('\n') == text.size() - 1);
    CHECK(text.find("hunter2") == std::string::npos);

    Entry ok;
    ok.seq = 4;
    ok.tool = "clipboard_read";
    ok.result = json{{"text", "hunter2"}, {"format", "text"}, {"length", 7}};
    ok.image = "4.png";
    const auto ok_line = trajectory_line(ok);
    CHECK(!ok_line.contains("error"));
    CHECK(ok_line.at("image") == "4.png");
    CHECK(ok_line.at("result").at("text") == "[7 chars]");
}

// ---- recording through the Session -----------------------------------------

std::filesystem::path fresh_directory() {
    const auto base = std::filesystem::temp_directory_path() /
                      ("cppautogui-cua-test-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::remove_all(base);
    return base;
}

std::vector<json> read_lines(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::vector<json> lines;
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(json::parse(line));
    }
    return lines;
}

void recording_session() {
    const auto dir = fresh_directory();
    const auto dir_utf8 = dir.string();
    {
        Fixture f;
        auto& s = f.session;
        CHECK(throws([&] { (void)s.call("start_recording", json{{"directory", "relative\\dir"}}); },
                     ErrorCode::InvalidArgument, "absolute"));
        CHECK(throws([&] { (void)s.call("start_recording", json{{"images", "yes"}}); },
                     ErrorCode::InvalidArgument, "invalid type"));
        const auto started = s.call("start_recording", json{{"directory", dir_utf8}, {"images", false}});
        CHECK(started.data.at("recording") == true);
        CHECK(started.data.at("images") == false);
        CHECK(throws([&] { (void)s.call("start_recording", json{{"directory", dir_utf8}}); },
                     ErrorCode::InvalidArgument, "already recording"));

        // 1: a failed clipboard_write (its text redacted, its error recorded)
        CHECK(throws([&] { (void)s.call("clipboard_write", json{{"text", "hunter2"}, {"x", 1}}); },
                     ErrorCode::InvalidArgument));
        // 2: a successful mouse_down
        (void)s.call("mouse_down", json::object());
        // not recorded
        CHECK(s.call("recording_status", json::object()).data.at("steps") == 2);
        // 3: a run step (type_text to a stale target), 4: the run itself
        const auto run = s.call("run", json{{"steps",
                                             {{{"tool", "type_text"},
                                               {"arguments", {{"target", "w9-9"}, {"text", "hunter2"}}}}}},
                                            {"settle_ms", 0}});
        CHECK(run.data.at("completed") == 0);
        CHECK(run.data.at("stopped_at") == 0);
        const auto stopped = s.call("stop_recording", json::object());
        CHECK(stopped.data.at("recording") == false);
        CHECK(stopped.data.at("steps") == 4);
        CHECK(stopped.data.at("write_error") == nullptr);
        // 5 would be this call; it is not recorded after stop.
        (void)s.call("release_inputs", json::object());
        CHECK(s.call("recording_status", json::object()).data.at("steps") == 4);
        // A folder that already holds a trajectory is refused.
        CHECK(throws([&] { (void)s.call("start_recording", json{{"directory", dir_utf8}}); },
                     ErrorCode::InvalidArgument, "already holds"));
    }
    const auto file = dir / "trajectory.jsonl";
    std::stringstream all;
    {
        std::ifstream raw(file, std::ios::binary);
        all << raw.rdbuf();
    }
    CHECK(all.str().find("hunter2") == std::string::npos);
    const auto lines = read_lines(file);
    CHECK(lines.size() == 4U);
    if (lines.size() == 4U) {
        for (std::size_t i = 0; i < lines.size(); ++i) {
            CHECK(lines[i].at("seq") == i + 1);
            CHECK(lines[i].at("started").get<std::string>().size() == 24U);
            CHECK(lines[i].at("image") == nullptr);
        }
        CHECK(lines[0].at("tool") == "clipboard_write");
        CHECK(lines[0].at("ok") == false);
        CHECK(lines[0].at("error").at("code") == "invalid_argument");
        CHECK(lines[0].at("arguments").at("text") == "[7 chars]");
        CHECK(lines[1].at("tool") == "mouse_down");
        CHECK(lines[1].at("ok") == true);
        CHECK(lines[1].at("result").at("held_buttons") == json({"left"}));
        CHECK(lines[2].at("tool") == "type_text");
        CHECK(lines[2].at("depth") == 1);
        CHECK(lines[2].at("ok") == false);
        CHECK(lines[3].at("tool") == "run");
        CHECK(lines[3].at("depth") == 0);
    }
    std::filesystem::remove_all(dir);
}

// ---- held-input ledger and stop watcher (threads) ---------------------------

// Every key's events must alternate down/up, starting with down: no lost and
// no double release.
bool alternates(const std::vector<std::string>& events) {
    std::map<std::string, bool> down;
    for (const auto& event : events) {
        const auto space = event.find(' ');
        const auto kind = event.substr(0, space);
        const auto key = event.substr(space + 1);
        if (kind == "down") {
            if (down[key]) return false;
            down[key] = true;
        } else {
            if (!down[key]) return false;
            down[key] = false;
        }
    }
    for (const auto& [key, held] : down) {
        if (held) return false;
    }
    return true;
}

void ledger_threads_press_and_release() {
    cua_input::HeldInputLedger ledger;
    FakeOps fake; // only used under the ledger mutex
    const auto worker = [&](const std::string& key) {
        for (int i = 0; i < 2000; ++i) {
            ledger.with([&](cua_input::HeldInputs& held) {
                held.press_key(held.check_hold(key), fake.ops());
            });
            ledger.with([&](cua_input::HeldInputs& held) {
                held.release_key(held.check_release(key), fake.ops());
            });
        }
    };
    std::thread a(worker, "a");
    std::thread b(worker, "b");
    a.join();
    b.join();
    CHECK(fake.events.size() == 8000U);
    CHECK(alternates(fake.events));
    CHECK(ledger.with([](cua_input::HeldInputs& held) { return held.empty(); }));
}

void ledger_release_all_races_press() {
    cua_input::HeldInputLedger ledger;
    FakeOps fake;
    std::atomic<bool> done{false};
    std::thread presser([&] {
        for (int i = 0; i < 3000; ++i) {
            ledger.with([&](cua_input::HeldInputs& held) {
                if (held.keys().empty()) {
                    held.press_key("shift", fake.ops());
                }
                if (!held.holds(MouseButton::Left)) {
                    held.press_button(MouseButton::Left, fake.ops());
                }
            });
        }
        done = true;
    });
    std::thread releaser([&] {
        while (!done) {
            (void)ledger.release_all(fake.ops());
        }
    });
    presser.join();
    releaser.join();
    (void)ledger.release_all(fake.ops());
    CHECK(ledger.with([](cua_input::HeldInputs& held) { return held.empty(); }));
    CHECK(alternates(fake.events));
    // A second release with nothing held does nothing (idempotent backstop).
    const auto count = fake.events.size();
    (void)ledger.release_all(fake.ops());
    CHECK(fake.events.size() == count);
    CHECK(ledger.button_mask() == (std::array<bool, 3>{}));
}

void watcher_fires_once_and_stops_promptly() {
    using clock = std::chrono::steady_clock;
    std::atomic<bool> tripped{false};
    std::atomic<int> releases{0};
    std::atomic<clock::rep> released_at{0};
    {
        StopReleaseWatcher watcher([&] { return tripped.load(); },
                                   [&] {
                                       released_at = clock::now().time_since_epoch().count();
                                       ++releases;
                                   });
        std::this_thread::sleep_for(std::chrono::milliseconds{60});
        CHECK(!watcher.fired());
        const auto trip = clock::now();
        tripped = true;
        while (!watcher.fired() && clock::now() - trip < std::chrono::seconds{2}) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        CHECK(watcher.fired());
        const auto latency = clock::time_point(clock::duration(released_at.load())) - trip;
        CHECK(latency < std::chrono::milliseconds{100});
        std::this_thread::sleep_for(std::chrono::milliseconds{80});
    }
    CHECK(releases == 1);

    // Shutdown does not wait for the poll interval.
    const auto start = clock::now();
    {
        StopReleaseWatcher idle([] { return false; }, [] {}, std::chrono::seconds{30});
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    CHECK(clock::now() - start < std::chrono::milliseconds{500});
}

// The regression the watcher exists for: a held button is released within
// ~100 ms of the trip with no further tool call, while a long read-only call
// (window_wait) is still running on the "stdio" thread.
void watcher_releases_during_long_read_only_call() {
    using clock = std::chrono::steady_clock;
    auto log = std::make_shared<RecordingBackend::Log>();
    auto owned = std::make_unique<RecordingBackend>(log);
    RecordingBackend& backend = *owned;
    autogui::AutoGui gui(std::move(owned), autogui::Settings::for_screen(1920, 1080));
    autogui::stop::StopLatch stop;
    Session session(gui, stop);
    cua_set_release_backend(session, backend);
    (void)session.call("mouse_down", json{{"button", "left"}});
    CHECK(log->snapshot() == std::vector<std::string>{"button left down"});

    StopReleaseWatcher watcher([&stop] { return stop.tripped(); },
                               [&session]() noexcept { cua_release_held_inputs(session); });
    std::atomic<bool> in_call{false};
    std::atomic<bool> call_done{false};
    std::thread stdio([&] {
        in_call = true;
        try {
            (void)session.call("window_wait",
                               json{{"title", "cppautogui-no-such-window-7f3a9c"}, {"state", "present"},
                                    {"timeout", 2}});
        } catch (...) {
            // Times out; only its duration matters.
        }
        call_done = true;
    });
    while (!in_call) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    const auto trip = clock::now();
    stop.trip();
    const auto released = [&] {
        const auto events = log->snapshot();
        return !events.empty() && events.back() == "button left up";
    };
    while (!released() && clock::now() - trip < std::chrono::seconds{3}) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    const auto latency = clock::now() - trip;
    CHECK(released());
    CHECK(latency < std::chrono::milliseconds{100});
    CHECK(!call_done); // the read-only call was still in flight
    stdio.join();
    CHECK(session.call("release_inputs", json::object()).data.at("held_buttons") == json::array());
    // Watcher and the next-call backstop released exactly once.
    CHECK((log->snapshot() == std::vector<std::string>{"button left down", "button left up"}));
}

} // namespace

int main() {
    failed_explicit_key_release_remains_retryable();
    held_key_validation();
    held_button_validation();
    press_failure_releases();
    release_all_order_and_failures();
    input_tool_arguments();
    mouse_hold_and_release();
    stop_releases_held_inputs();
    session_end_releases_held_inputs();
    clipboard_validation();
    clipboard_arguments();
    redaction();
    trimming();
    time_and_base64();
    jsonl_format();
    recording_session();
    ledger_threads_press_and_release();
    ledger_release_all_races_press();
    watcher_fires_once_and_stops_promptly();
    watcher_releases_during_long_read_only_call();
    if (failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("cua_test: all checks passed");
    return 0;
}
