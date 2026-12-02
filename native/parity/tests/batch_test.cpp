// Tests for wait_change, run and screensaver: ports of the Rust unit tests
// in rsautogui src/diff.rs, mcp/change.rs, mcp/batch.rs, mcp/screensaver.rs
// and commands/screensaver.rs (commit 3e52013), plus parity checks of the
// C++ structure. Synthetic frames, a fake clock, a fake step dispatcher and
// a fake screensaver platform: nothing here changes screensaver or power
// settings, stops a screensaver, injects input or changes focus. Live access
// is limited to a read-only display capture and a read-only screensaver
// status query.
#include "../batch_tools.hpp"
#include "../change_tools.hpp"
#include "../errors.hpp"
#include "../module_state.hpp"
#include "../screensaver_tools.hpp"
#include "../session.hpp"

#include <autogui/backend.hpp>
#include <autogui/diff.hpp>
#include <autogui/error.hpp>
#include <autogui/gui.hpp>
#include <autogui/settings.hpp>
#include <autogui/stop.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

namespace parity = cppautogui::native::parity;
namespace ss = cppautogui::native::parity::screensaver;
using autogui::Error;
using autogui::ErrorCode;
using autogui::Rect;
using autogui::Rgb;
using autogui::Screenshot;
using nlohmann::json;
using namespace std::chrono_literals;

namespace {

int failures = 0;
int checks = 0;

void expect(bool ok, const std::string& what, int line) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL line %d: %s\n", line, what.c_str());
    }
}
#define CHECK(...) expect((__VA_ARGS__), #__VA_ARGS__, __LINE__)
#define CHECK_MSG(cond, msg) expect((cond), std::string(#cond) + " -- " + (msg), __LINE__)

// Runs `f`; true when it throws autogui::Error with `code` whose message
// contains `part`.
template <class F> bool throws_error(F&& f, ErrorCode code, const std::string& part = {}) {
    try {
        f();
    } catch (const Error& e) {
        if (e.code() != code || std::string(e.what()).find(part) == std::string::npos) {
            std::printf("  got Error(%s): %s\n", autogui::error_code_name(e.code()), e.what());
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        std::printf("  got std::exception: %s\n", e.what());
        return false;
    }
    std::printf("  no exception\n");
    return false;
}
// True when `f` throws std::invalid_argument with exactly `message`
// (or containing it when `exact` is false).
template <class F>
bool throws_decode(F&& f, const std::string& message, bool exact = true) {
    try {
        f();
    } catch (const std::invalid_argument& e) {
        const std::string what = e.what();
        if (exact ? what == message : what.find(message) != std::string::npos) {
            return true;
        }
        std::printf("  got invalid_argument: %s\n", what.c_str());
        return false;
    } catch (const std::exception& e) {
        std::printf("  got other exception: %s\n", e.what());
        return false;
    }
    std::printf("  no exception\n");
    return false;
}
template <class F> bool throws_any(F&& f) {
    try {
        f();
    } catch (...) {
        return true;
    }
    return false;
}

// A clock that only moves when the code under test sleeps.
struct FakeClock {
    std::chrono::steady_clock::time_point t{};
    std::chrono::nanoseconds slept{0};
    int sleeps{0};
    parity::Timing timing() {
        return parity::Timing{
            [this] { return t; },
            [this](std::chrono::nanoseconds d) {
                t += d;
                slept += d;
                ++sleeps;
            },
        };
    }
};

// ---- src/diff.rs -------------------------------------------------------------

void set(Screenshot& shot, int x, int y, Rgb v) { shot.set_pixel(x, y, v); }

void diff_tests() {
    // identical_frames_have_no_diff
    {
        const auto a = Screenshot::solid(4, 3, Rgb{9, 9, 9});
        const auto d = autogui::diff_frames(a, Screenshot(a), 0);
        CHECK(d.ratio == 0.0);
        CHECK(!d.bounds.has_value());
    }
    // ratio_and_bounds_cover_differing_pixels
    {
        const auto a = Screenshot::solid(10, 10, Rgb{0, 0, 0});
        auto b = a;
        set(b, 2, 3, Rgb{255, 0, 0});
        set(b, 5, 7, Rgb{0, 255, 0});
        const auto d = autogui::diff_frames(a, b, 0);
        CHECK(std::abs(d.ratio - 0.02) < 1e-12);
        CHECK(d.bounds == (Rect{2, 3, 4, 5}));
    }
    // tolerance_is_per_channel_and_exclusive
    {
        const auto a = Screenshot::solid(2, 2, Rgb{100, 100, 100});
        auto b = a;
        set(b, 0, 0, Rgb{108, 92, 100});
        CHECK(autogui::diff_frames(a, b, 8).ratio == 0.0);
        CHECK(std::abs(autogui::diff_frames(a, b, 7).ratio - 0.25) < 1e-12);
    }
    // size_mismatch_is_invalid_argument
    {
        const auto a = Screenshot::solid(2, 2, Rgb{});
        const auto b = Screenshot::solid(3, 2, Rgb{});
        CHECK(throws_error([&] { (void)autogui::diff_frames(a, b, 0); }, ErrorCode::InvalidArgument,
                           "frames differ in size"));
    }
    // Empty frames: ratio 0, no bounds (Rust total == 0 branch).
    {
        const auto d = autogui::diff_frames(Screenshot(0, 4, {}), Screenshot(0, 4, {}), 0);
        CHECK(d.ratio == 0.0 && !d.bounds);
    }
}

// ---- mcp/change.rs -----------------------------------------------------------

parity::ChangePoll quick(int timeout_ms, double threshold) {
    parity::ChangePoll p;
    p.threshold = threshold;
    p.tolerance = 0;
    p.timeout = std::chrono::milliseconds{timeout_ms};
    p.settle = 0ms;
    p.interval = 5ms;
    return p;
}
Screenshot grey(std::uint8_t v) { return Screenshot::solid(10, 10, Rgb{v, v, v}); }
const parity::Check ok_check = [] {};

void change_tests() {
    // reports_change_with_ratio_and_bounds
    {
        FakeClock clock;
        int n = 0;
        const auto out = parity::poll_change(
            [&]() -> parity::ChangeFrame {
                if (++n < 3) {
                    return grey(0);
                }
                auto f = grey(0);
                f.set_pixel(0, 0, Rgb{255, 255, 255});
                return f;
            },
            quick(1000, 0.01), ok_check, clock.timing());
        CHECK(out.changed);
        CHECK(std::abs(out.ratio - 0.01) < 1e-12);
        CHECK(out.bounds == (Rect{0, 0, 1, 1}));
        CHECK(!out.reason);
        CHECK(out.elapsed_ms == 10); // two 5 ms intervals after the baseline
    }
    // timeout_is_not_an_error_and_keeps_max_ratio
    {
        FakeClock clock;
        const auto out = parity::poll_change([] { return parity::ChangeFrame(grey(0)); },
                                             quick(30, 0.5), ok_check, clock.timing());
        CHECK(!out.changed);
        CHECK(out.ratio == 0.0);
        CHECK(!out.bounds);
        CHECK(out.elapsed_ms == 30);
    }
    // below_threshold_change_keeps_waiting
    {
        FakeClock clock;
        int n = 0;
        const auto out = parity::poll_change(
            [&]() -> parity::ChangeFrame {
                auto f = grey(0);
                if (++n > 1) {
                    f.set_pixel(0, 0, Rgb{255, 255, 255});
                }
                return f;
            },
            quick(30, 0.5), ok_check, clock.timing());
        CHECK(!out.changed);
        CHECK(std::abs(out.ratio - 0.01) < 1e-12);
        CHECK(!out.bounds);
    }
    // check_error_cancels_the_wait
    {
        FakeClock clock;
        int calls = 0;
        const parity::Check check = [&] {
            if (++calls > 3) {
                throw Error(ErrorCode::Stopped, "stopped");
            }
        };
        CHECK(throws_error(
            [&] {
                (void)parity::poll_change([] { return parity::ChangeFrame(grey(0)); },
                                          quick(5000, 0.5), check, clock.timing());
            },
            ErrorCode::Stopped));
    }
    // foreground_loss_after_baseline_is_a_change
    {
        FakeClock clock;
        int n = 0;
        const auto out = parity::poll_change(
            [&]() -> parity::ChangeFrame {
                if (++n < 3) {
                    return grey(0);
                }
                return std::nullopt;
            },
            quick(1000, 0.5), ok_check, clock.timing());
        CHECK(out.changed);
        CHECK(out.ratio == 1.0);
        CHECK(out.reason == std::optional<std::string>("foreground_lost"));
        CHECK(!out.bounds);
    }
    // foreground_loss_at_baseline_is_an_error
    {
        FakeClock clock;
        CHECK(throws_error(
            [&] {
                (void)parity::poll_change([] { return parity::ChangeFrame(); }, quick(100, 0.5),
                                          ok_check, clock.timing());
            },
            ErrorCode::PermissionDenied, "target window lost foreground focus"));
    }
    // size_change_is_a_change
    {
        FakeClock clock;
        int n = 0;
        const auto out = parity::poll_change(
            [&]() -> parity::ChangeFrame {
                return ++n < 2 ? grey(0) : Screenshot::solid(12, 10, Rgb{});
            },
            quick(1000, 0.5), ok_check, clock.timing());
        CHECK(out.changed);
        CHECK(out.reason == std::optional<std::string>("resized"));
        CHECK(!out.bounds);
    }
    // Polling cadence: settle first, then one frame per 100 ms interval until
    // the timeout (baseline + 10 frames for 1 s); check runs every slice.
    {
        FakeClock clock;
        int frames = 0;
        int polls = 0;
        auto p = parity::parse_change(json{{"display", "d1-0"}, {"timeout", 1}, {"settle_ms", 40}}).poll;
        CHECK(p.interval == 100ms && p.settle == 40ms && p.tolerance == 8);
        CHECK(std::abs(p.threshold - 0.01) < 1e-12);
        const auto out = parity::poll_change(
            [&] {
                ++frames;
                return parity::ChangeFrame(grey(0));
            },
            p, [&] { ++polls; }, clock.timing());
        CHECK(frames == 11);
        CHECK(out.elapsed_ms == 1000);
        CHECK(clock.slept == 1040ms);
        CHECK(polls >= 1 + 3 + 10 * 7); // 16 ms slices
    }
    // Timeout 0: one comparison frame, no waiting after the baseline.
    {
        FakeClock clock;
        int frames = 0;
        auto p = parity::parse_change(json{{"target", "w1-0"}, {"timeout", 0}}).poll;
        const auto out = parity::poll_change(
            [&] {
                ++frames;
                return parity::ChangeFrame(grey(0));
            },
            p, ok_check, clock.timing());
        CHECK(frames == 2 && !out.changed && out.elapsed_ms == 0);
    }
    // Tolerance applies (default 8): a +8 change is noise.
    {
        FakeClock clock;
        int n = 0;
        auto p = parity::parse_change(json{{"target", "w1-0"}, {"timeout", 0.2}, {"threshold", 0}}).poll;
        const auto out = parity::poll_change(
            [&] { return parity::ChangeFrame(grey(++n == 1 ? 100 : 108)); }, p, ok_check,
            clock.timing());
        CHECK(!out.changed && out.ratio == 0.0); // threshold 0 still needs a changed pixel
    }

    // argument_validation
    const auto bad = [](const json& args) {
        return throws_any([&] { (void)parity::parse_change(args); });
    };
    CHECK(bad(json::object()));
    CHECK(bad(json{{"target", "w1-0"}, {"display", "d1-0"}}));
    CHECK(bad(json{{"target", "w1-0"}, {"threshold", 2}}));
    CHECK(bad(json{{"target", "w1-0"}, {"tolerance", 300}}));
    CHECK(bad(json{{"target", "w1-0"}, {"timeout", 31}}));
    CHECK(bad(json{{"target", "w1-0"}, {"settle_ms", 2001}}));
    CHECK(bad(json{{"target", "w1-0"}, {"region", {{"x", 0}, {"y", 0}, {"width", 0}, {"height", 1}}}}));
    CHECK(bad(json{{"target", "w1-0"}, {"bogus", 1}}));
    CHECK(!bad(json{{"display", "d1-0"}, {"timeout", 0}}));
    // Exact messages (Rust Error::InvalidArgument texts and serde wording).
    CHECK(throws_error([] { (void)parity::parse_change(json::object()); }, ErrorCode::InvalidArgument,
                       "supply exactly one of target or display"));
    CHECK(throws_error([] { (void)parity::parse_change(json{{"target", "w"}, {"threshold", -0.1}}); },
                       ErrorCode::InvalidArgument, "threshold must be 0..1"));
    CHECK(throws_error([] { (void)parity::parse_change(json{{"target", "w"}, {"tolerance", 256}}); },
                       ErrorCode::InvalidArgument, "tolerance must be 0..255"));
    CHECK(throws_error([] { (void)parity::parse_change(json{{"target", "w"}, {"timeout", -1}}); },
                       ErrorCode::InvalidArgument, "timeout must be 0..30 seconds"));
    CHECK(throws_error([] { (void)parity::parse_change(json{{"target", "w"}, {"settle_ms", 2001}}); },
                       ErrorCode::InvalidArgument, "settle_ms must be 0..2000"));
    CHECK(throws_error(
        [] {
            (void)parity::parse_change(
                json{{"target", "w"}, {"region", {{"x", 0}, {"y", 0}, {"width", 5}, {"height", -1}}}});
        },
        ErrorCode::InvalidArgument, "region must have positive size"));
    CHECK(throws_decode([] { (void)parity::parse_change(json{{"target", "w"}, {"bogus", 1}}); },
                        "invalid tool arguments: unknown field `bogus`, expected one of `target`, "
                        "`display`, `region`, `threshold`, `tolerance`, `timeout`, `settle_ms`"));
    CHECK(throws_decode([] { (void)parity::parse_change(json{{"target", 3}}); },
                        "invalid tool arguments: invalid type: integer `3`, expected a string"));
    CHECK(throws_decode([] { (void)parity::parse_change(json{{"target", "w"}, {"tolerance", -1}}); },
                        "invalid tool arguments: invalid value: integer `-1`, expected u32"));
    CHECK(throws_decode([] { (void)parity::parse_change(json{{"target", "w"}, {"timeout", "5"}}); },
                        "invalid tool arguments: invalid type: string \"5\", expected f64"));
    CHECK(throws_decode(
        [] { (void)parity::parse_change(json{{"target", "w"}, {"region", {{"x", 0}, {"y", 0}, {"width", 1}}}}); },
        "invalid tool arguments: missing field `height`"));
    CHECK(throws_decode(
        [] {
            (void)parity::parse_change(
                json{{"target", "w"}, {"region", {{"x", 0}, {"y", 0}, {"width", 1}, {"height", 1}, {"z", 1}}}});
        },
        "invalid tool arguments: unknown field `z`, expected one of `x`, `y`, `width`, `height`"));
    CHECK(throws_decode([] { (void)parity::parse_change(json::array()); },
                        "invalid tool arguments: invalid type: sequence, expected struct Args"));
    // Null optional fields are None.
    CHECK(!bad(json{{"target", "w"}, {"display", nullptr}, {"threshold", nullptr}}));
    {
        const auto r = parity::parse_change(
            json{{"display", "d1-0"}, {"region", {{"x", 1}, {"y", 2}, {"width", 3}, {"height", 4}}},
                 {"timeout", 2.5}, {"threshold", 1}, {"tolerance", 0}});
        CHECK(r.display == std::optional<std::string>("d1-0") && !r.target);
        CHECK(r.region == std::optional<Rect>(Rect{1, 2, 3, 4}));
        CHECK(r.poll.timeout == 2500ms && r.poll.threshold == 1.0 && r.poll.tolerance == 0);
    }

    // Result shape (structuredContent).
    {
        const auto changed = parity::change_result({std::nullopt, true, 0.25, Rect{1, 2, 3, 4}, 120});
        CHECK(changed == json::parse(R"({"changed":true,"ratio":0.25,"elapsed_ms":120,
                                         "bounds":{"left":1,"top":2,"width":3,"height":4}})"));
        const auto lost = parity::change_result({"foreground_lost", true, 1.0, std::nullopt, 7});
        CHECK(lost == json::parse(R"({"changed":true,"ratio":1.0,"bounds":null,"elapsed_ms":7,
                                      "reason":"foreground_lost"})"));
        CHECK(lost.dump() ==
              R"({"bounds":null,"changed":true,"elapsed_ms":7,"ratio":1.0,"reason":"foreground_lost"})");
    }
}

// The tool entry point through a Session (FakeBackend: no input possible).
struct Fixture {
    autogui::AutoGui gui{std::make_unique<autogui::FakeBackend>(1920, 1080),
                         autogui::Settings::for_screen(1920, 1080)};
    autogui::stop::StopLatch stop;
    parity::Session session{gui, stop};
};

void call_change_tests() {
    {
        Fixture f;
        FakeClock clock;
        // Arguments are validated before any lookup or capture.
        CHECK(throws_error([&] {
            (void)parity::call_change(f.session, "wait_change", json{{"target", "w1-0"}, {"timeout", 31}},
                                      ok_check, clock.timing());
        }, ErrorCode::InvalidArgument, "timeout must be 0..30 seconds"));
        CHECK(throws_error([&] {
            (void)parity::call_change(f.session, "wait_change", json{{"target", "w1-0"}}, ok_check,
                                      clock.timing());
        }, ErrorCode::InvalidArgument, "unknown/stale target; call windows_list again"));
        CHECK(throws_error([&] {
            (void)parity::call_change(f.session, "wait_change", json{{"display", "d1-0"}}, ok_check,
                                      clock.timing());
        }, ErrorCode::InvalidArgument, "unknown/stale display; call displays_list again"));
        CHECK(clock.sleeps == 0);
    }
    // Live, read-only: wait on the real primary display with timeout 0 and
    // a region (two GDI captures, no input). The fake backend's cursor sits
    // in the middle, so the corner fail-safe cannot trip.
    {
        auto backend = std::make_unique<autogui::FakeBackend>(1920, 1080);
        backend->set_pos(autogui::Point{500, 500});
        autogui::AutoGui gui{std::move(backend), autogui::Settings::for_screen(1920, 1080)};
        autogui::stop::StopLatch stop;
        parity::Session session{gui, stop};
        const auto displays = session.register_displays(parity::Display::all(), ok_check);
        CHECK(!displays.empty());
        if (!displays.empty()) {
            const auto key = displays.front().at("display").get<std::string>();
            const auto result = parity::call_change(
                session, "wait_change",
                json{{"display", key}, {"timeout", 0}, {"region", {{"x", 0}, {"y", 0}, {"width", 16}, {"height", 16}}}},
                ok_check);
            CHECK(result.data.contains("changed") && result.data.contains("ratio") &&
                  result.data.contains("bounds") && result.data.contains("elapsed_ms"));
            CHECK(!result.png_base64);
            CHECK(!session.capture.has_value());
            // A region outside the frame fails the crop like Screenshot::region.
            CHECK(throws_error([&] {
                (void)parity::call_change(
                    session, "wait_change",
                    json{{"display", key}, {"timeout", 0},
                         {"region", {{"x", 100000}, {"y", 0}, {"width", 4}, {"height", 4}}}},
                    ok_check);
            }, ErrorCode::InvalidArgument, "region does not intersect image"));
        }
    }
}

// ---- mcp/batch.rs ------------------------------------------------------------

json steps(const std::vector<std::string>& names) {
    json list = json::array();
    for (const auto& n : names) {
        list.push_back({{"tool", n}});
    }
    return json{{"steps", list}};
}
parity::ToolResult mcp(json structured, bool with_image) {
    return parity::ToolResult{std::move(structured),
                              with_image ? std::optional<std::string>("AAAA") : std::nullopt};
}
parity::BatchOutcome run(const parity::Batch& batch, const parity::StepFn& exec,
                         const parity::Check& check) {
    FakeClock clock;
    auto zero = batch;
    zero.settle = 0ms; // Rust tests run with Duration::ZERO
    return parity::execute_batch(zero, exec, check, clock.timing());
}

void batch_tests() {
    // validates_step_count_and_names
    {
        const auto bad = [](const json& a) { return throws_any([&] { (void)parity::parse_batch(a); }); };
        CHECK(bad(steps({})));
        CHECK(bad(steps(std::vector<std::string>(9, "cursor_position"))));
        CHECK(!bad(steps(std::vector<std::string>(8, "cursor_position"))));
        CHECK(bad(steps({"app_launch"})));
        CHECK(bad(steps({"screensaver"})));
        CHECK(bad(steps({"run"})));
        CHECK(bad(steps({"nope"})));
        CHECK(!bad(steps({"ui_click", "paste_text", "wait_change"})));
        CHECK(bad(json::parse(R"({"steps":[{"tool":"capture","arguments":3}]})")));
        CHECK(bad(json::parse(R"({"steps":[{"tool":"capture"}],"image":"all"})")));
        CHECK(bad(json::parse(R"({"steps":[{"tool":"capture"}],"settle_ms":5000})")));
        // Exact texts.
        CHECK(throws_error([] { (void)parity::parse_batch(steps({})); }, ErrorCode::InvalidArgument,
                           "steps must contain 1..8 entries"));
        CHECK(throws_error([] { (void)parity::parse_batch(steps({"screensaver"})); },
                           ErrorCode::InvalidArgument, "run cannot contain run, app_launch or screensaver"));
        CHECK(throws_error([] { (void)parity::parse_batch(steps({"nope"})); }, ErrorCode::InvalidArgument,
                           "unknown tool in steps"));
        CHECK(throws_error(
            [] { (void)parity::parse_batch(json::parse(R"({"steps":[{"tool":"capture","arguments":[1]}]})")); },
            ErrorCode::InvalidArgument, "step arguments must be an object"));
        CHECK(throws_error(
            [] { (void)parity::parse_batch(json::parse(R"({"steps":[{"tool":"capture"}],"image":"all"})")); },
            ErrorCode::InvalidArgument, "image must be none or last"));
        CHECK(throws_error(
            [] { (void)parity::parse_batch(json::parse(R"({"steps":[{"tool":"capture"}],"settle_ms":2001})")); },
            ErrorCode::InvalidArgument, "settle_ms must be 0..2000"));
        CHECK(throws_decode([] { (void)parity::parse_batch(json::object()); },
                            "invalid tool arguments: missing field `steps`"));
        CHECK(throws_decode([] { (void)parity::parse_batch(json{{"steps", json::array()}, {"x", 1}}); },
                            "invalid tool arguments: unknown field `x`, expected one of `steps`, "
                            "`settle_ms`, `image`"));
        CHECK(throws_decode(
            [] { (void)parity::parse_batch(json::parse(R"({"steps":[{"tool":"capture","args":{}}]})")); },
            "invalid tool arguments: unknown field `args`, expected `tool` or `arguments`"));
        CHECK(throws_decode([] { (void)parity::parse_batch(json::parse(R"({"steps":[{}]})")); },
                            "invalid tool arguments: missing field `tool`"));
        CHECK(throws_decode([] { (void)parity::parse_batch(json{{"steps", 1}}); },
                            "invalid tool arguments: invalid type: integer `1`, expected a sequence"));
        CHECK(throws_decode([] { (void)parity::parse_batch(json::parse(R"({"steps":[3]})")); },
                            "invalid tool arguments: invalid type: integer `3`, expected struct Step"));
        // Defaults: settle 100 ms, image none, null/absent arguments are {}.
        const auto b = parity::parse_batch(
            json::parse(R"({"steps":[{"tool":"capture","arguments":null},{"tool":"cursor_position"}]})"));
        CHECK(b.settle == 100ms && !b.image_last && b.steps.size() == 2);
        CHECK(b.steps[0].arguments == json::object() && b.steps[1].arguments == json::object());
        // Every rsautogui tool except the forbidden three is a valid step.
        CHECK(parity::rsautogui_tool_names.size() == 27);
        for (const auto name : parity::rsautogui_tool_names) {
            const bool forbidden = name == "run" || name == "app_launch" || name == "screensaver";
            CHECK_MSG(bad(steps({std::string(name)})) == forbidden, std::string(name));
        }
    }
    // last_capture_id_is_substituted
    {
        const auto batch = parity::parse_batch(json::parse(R"({"steps":[
            {"tool":"capture","arguments":{"target":"w1-0"}},
            {"tool":"click_at","arguments":{"capture_id":"$last","x":1,"y":2}}]})"));
        std::vector<std::pair<std::string, json>> seen;
        const auto out = run(batch, [&](const std::string& tool, const json& args) {
            seen.emplace_back(tool, args);
            return tool == "capture" ? mcp(json{{"capture_id", "c7"}}, true) : mcp(json::object(), false);
        }, ok_check);
        CHECK(out.summary["completed"] == 2);
        CHECK(out.summary["stopped_at"].is_null());
        CHECK(seen.size() == 2 && seen[1].second["capture_id"] == "c7");
        CHECK(seen[1].second["x"] == 1 && seen[0].second == json{{"target", "w1-0"}});
    }
    // capture_id_is_found_in_text_block_too: in C++ a step result is always
    // the structured data, so the capture_id comes from there; a later
    // capture replaces an earlier one, non-string ids are ignored.
    {
        const auto batch = parity::parse_batch(json::parse(R"({"steps":[
            {"tool":"capture"},{"tool":"display_capture"},{"tool":"cursor_position"},
            {"tool":"click_at","arguments":{"capture_id":"$last"}}]})"));
        int i = 0;
        json last_args;
        const auto out = run(batch, [&](const std::string&, const json& args) {
            last_args = args;
            ++i;
            if (i == 1) return mcp(json{{"capture_id", "c3"}}, false);
            if (i == 2) return mcp(json{{"capture_id", "c4"}}, false);
            if (i == 3) return mcp(json{{"capture_id", 5}}, false);
            return mcp(json::object(), false);
        }, ok_check);
        CHECK(out.summary["completed"] == 4 && last_args["capture_id"] == "c4");
    }
    // last_without_capture_fails_the_step
    {
        const auto batch =
            parity::parse_batch(json::parse(R"({"steps":[{"tool":"click_at","arguments":{"capture_id":"$last"}}]})"));
        int calls = 0;
        const auto out = run(batch, [&](const std::string&, const json&) {
            ++calls;
            return mcp(json::object(), false);
        }, ok_check);
        CHECK(calls == 0);
        CHECK(out.summary["stopped_at"] == 0);
        CHECK(out.summary["results"][0]["ok"] == false);
        CHECK(out.summary["results"][0]["error"]["code"] == "invalid_argument");
        CHECK(out.summary["results"][0]["error"]["message"] ==
              "invalid argument: $last used before any capture in this batch");
        CHECK(out.summary["results"][0]["tool"] == "click_at");
    }
    // stops_at_first_failure
    {
        const auto batch = parity::parse_batch(steps({"capture", "click_at", "scroll"}));
        int calls = 0;
        const auto out = run(batch, [&](const std::string& tool, const json&) {
            ++calls;
            if (tool == "click_at") {
                throw Error(ErrorCode::Stopped, "stopped");
            }
            return mcp(json{{"ok", true}}, false);
        }, ok_check);
        CHECK(calls == 2);
        CHECK(out.summary["completed"] == 1);
        CHECK(out.summary["stopped_at"] == 1);
        CHECK(out.summary["results"].size() == 2);
        CHECK(out.summary["results"][1]["error"]["code"] == "stopped");
        CHECK(out.summary["results"][0] == json::parse(R"({"tool":"capture","ok":true,"result":{"ok":true}})"));
        // The error object is the structured tool error.
        const auto& error = out.summary["results"][1]["error"];
        CHECK(error.contains("message") && error.contains("hint") && error.contains("retryable"));
    }
    // only_stop_failsafe_and_cancel_are_fatal
    {
        const auto mk = [](const char* code) {
            return json{{"results", json::array({{{"ok", false}, {"error", {{"code", code}}}}})}};
        };
        CHECK(parity::fatal_code(mk("stopped")) == std::optional<std::string>("stopped"));
        CHECK(parity::fatal_code(mk("fail_safe")) == std::optional<std::string>("fail_safe"));
        CHECK(parity::fatal_code(mk("cancelled")) == std::optional<std::string>("cancelled"));
        CHECK(!parity::fatal_code(mk("invalid_argument")));
        CHECK(!parity::fatal_code(json{{"results", json::array({{{"ok", true}}})}}));
    }
    // failsafe_step_failure_keeps_its_code
    {
        const auto batch = parity::parse_batch(steps({"capture"}));
        const auto out = run(batch, [](const std::string&, const json&) -> parity::ToolResult {
            throw Error(ErrorCode::FailSafe, "fail-safe triggered at corner (0, 0)");
        }, ok_check);
        CHECK(parity::fatal_code(out.summary) == std::optional<std::string>("fail_safe"));
    }
    // check_runs_before_every_step_and_can_stop
    {
        const auto batch = parity::parse_batch(steps({"capture", "capture", "capture"}));
        int checks_seen = 0;
        (void)run(batch, [](const std::string&, const json&) { return mcp(json::object(), false); },
                  [&] { ++checks_seen; });
        CHECK(checks_seen >= 3);

        int n = 0;
        int ran = 0;
        const auto out = run(batch, [&](const std::string&, const json&) {
            ++ran;
            return mcp(json::object(), false);
        }, [&] {
            if (++n > 1) {
                throw Error(ErrorCode::Stopped, "stopped");
            }
        });
        CHECK(ran == 1);
        CHECK(out.summary["stopped_at"] == 1);
        CHECK(out.summary["results"][1]["error"]["code"] == "stopped");
    }
    // images_are_stripped_unless_last
    {
        const auto exec = [](const std::string&, const json&) { return mcp(json{{"capture_id", "c1"}}, true); };
        const auto none = parity::parse_batch(steps({"capture", "capture"}));
        const auto out = run(none, exec, ok_check);
        CHECK(!out.png_base64);
        CHECK(out.summary.dump().find("AAAA") == std::string::npos);
        CHECK(out.summary.dump().find("_image") == std::string::npos);

        const auto last = parity::parse_batch(
            json::parse(R"({"steps":[{"tool":"capture"},{"tool":"capture"}],"image":"last"})"));
        const auto kept = run(last, exec, ok_check);
        CHECK(kept.png_base64 == std::optional<std::string>("AAAA"));
        CHECK(kept.summary.dump().find("AAAA") == std::string::npos);
        // Only the final step's image, and only when it succeeded.
        int i = 0;
        const auto partial = run(last, [&](const std::string&, const json&) {
            if (++i == 2) {
                throw Error(ErrorCode::InvalidArgument, "x");
            }
            return mcp(json::object(), true);
        }, ok_check);
        CHECK(!partial.png_base64);
        i = 0;
        const auto first_only = run(last, [&](const std::string&, const json&) {
            return mcp(json::object(), ++i == 1);
        }, ok_check);
        CHECK(!first_only.png_base64);
    }
    // settle_ms waits between steps only, sliced, with check in every slice.
    {
        const auto batch = parity::parse_batch(
            json::parse(R"({"steps":[{"tool":"capture"},{"tool":"capture"},{"tool":"capture"}],"settle_ms":50})"));
        FakeClock clock;
        int polls = 0;
        (void)parity::execute_batch(batch, [](const std::string&, const json&) { return mcp(json::object(), false); },
                                    [&] { ++polls; }, clock.timing());
        CHECK(clock.slept == 100ms);
        CHECK(clock.sleeps == 8); // 16+16+16+2 per settle
        CHECK(polls == 3 + 2 * 5);
    }
    // Cancellation inside a settle wait fails the next step as cancelled.
    {
        const auto batch = parity::parse_batch(
            json::parse(R"({"steps":[{"tool":"capture"},{"tool":"capture"}],"settle_ms":2000})"));
        FakeClock clock;
        int ran = 0;
        const auto out = parity::execute_batch(
            batch,
            [&](const std::string&, const json&) {
                ++ran;
                return mcp(json::object(), false);
            },
            [&] {
                if (clock.slept > 500ms) {
                    throw parity::cancelled();
                }
            },
            clock.timing());
        CHECK(ran == 1 && out.summary["stopped_at"] == 1);
        CHECK(out.summary["results"][1]["error"]["code"] == "cancelled");
    }
    // call_batch: summary as structured data, fatal code, image, error flag.
    {
        Fixture f;
        FakeClock clock;
        const auto ok = parity::call_batch(
            f.session, "run", json::parse(R"({"steps":[{"tool":"capture"}],"image":"last"})"), ok_check,
            [](const std::string&, const json&) { return mcp(json{{"capture_id", "c1"}}, true); },
            clock.timing());
        CHECK(ok.data == json::parse(
            R"({"completed":1,"stopped_at":null,"results":[{"tool":"capture","ok":true,"result":{"capture_id":"c1"}}]})"));
        CHECK(ok.png_base64 == std::optional<std::string>("AAAA"));
        CHECK(!parity::run_is_error(ok));

        const auto soft = parity::call_batch(
            f.session, "run", steps({"capture"}), ok_check,
            [](const std::string&, const json&) -> parity::ToolResult {
                throw Error(ErrorCode::InvalidArgument, "capture expired; capture again");
            },
            clock.timing());
        CHECK(!soft.data.contains("code") && !parity::run_is_error(soft));
        CHECK(soft.data["stopped_at"] == 0 && soft.data["completed"] == 0);

        const auto fatal = parity::call_batch(
            f.session, "run", steps({"capture", "click_at"}), ok_check,
            [](const std::string& tool, const json&) -> parity::ToolResult {
                if (tool == "click_at") {
                    throw parity::cancelled();
                }
                return mcp(json::object(), false);
            },
            clock.timing());
        CHECK(fatal.data["code"] == "cancelled" && parity::run_is_error(fatal));
        CHECK(fatal.data["results"][1]["error"]["code"] == "cancelled");

        // Bad arguments never reach the dispatcher.
        int dispatched = 0;
        CHECK(throws_error([&] {
            (void)parity::call_batch(f.session, "run", steps({"run"}), ok_check,
                                     [&](const std::string&, const json&) {
                                         ++dispatched;
                                         return mcp(json::object(), false);
                                     },
                                     clock.timing());
        }, ErrorCode::InvalidArgument, "run cannot contain"));
        CHECK(dispatched == 0);
    }
    // Steps re-enter the real Session::call: per-step stop latch, proof
    // rules and argument decoding apply; a stopped step is fatal.
    {
        Fixture f;
        FakeClock clock;
        const auto dispatch = [&](const std::string& tool, const json& args) {
            return f.session.call(tool, args, ok_check);
        };
        const auto bad_args = parity::call_batch(
            f.session, "run", json::parse(R"({"steps":[{"tool":"displays_list","arguments":{"x":1}}]})"),
            ok_check, dispatch, clock.timing());
        CHECK(bad_args.data["results"][0]["error"]["code"] == "invalid_argument");
        CHECK(!parity::run_is_error(bad_args));
        f.stop.trip();
        const auto stopped = parity::call_batch(
            f.session, "run", json::parse(R"({"steps":[{"tool":"click_at","arguments":{}}]})"),
            ok_check, dispatch, clock.timing());
        CHECK(stopped.data["code"] == "stopped" && parity::run_is_error(stopped));
    }
}

// ---- screensaver ---------------------------------------------------------------

void command_tests() {
    // accepts_commands_and_default_duration
    using ss::Command;
    const std::vector<std::pair<std::vector<std::string>, ss::ParsedCommand>> good{
        {{}, {Command::Status, 0}},
        {{"status"}, {Command::Status, 0}},
        {{"pause"}, {Command::Pause, 900}},
        {{"pause", "1"}, {Command::Pause, 1}},
        {{"pause", "86400"}, {Command::Pause, 86'400}},
        {{"resume"}, {Command::Resume, 0}},
        {{"stop"}, {Command::Stop, 0}},
        {{"pause", "60", "--managed"}, {Command::ManagedPause, 60}},
    };
    for (const auto& [args, command] : good) {
        bool same = false;
        try {
            same = ss::parse_command(args) == command;
        } catch (...) {
        }
        CHECK(same);
    }
    // rejects_invalid_duration_and_extra_arguments
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"pause", "0"}, {"pause", "86401"}, {"pause", "-1"}, {"pause", "NaN"}, {"pause", "1.5"},
             {"pause", "1", "2"}, {"status", "extra"}, {"resume", "extra"}, {"stop", "extra"},
             {"disable"}, {"pause", "99999999999999999999999"}}) {
        CHECK(throws_error([&] { (void)ss::parse_command(args); }, ErrorCode::InvalidArgument,
                           "use screensaver status|pause [1..86400 seconds]|resume|stop"));
    }
    // recovery_record_roundtrips_and_rejects_other_logons
    for (const bool original : {false, true}) {
        const ss::Record record{original};
        const auto encoded = record.encode("0000000000001234");
        CHECK(ss::Record::decode(encoded, "0000000000001234") == record);
        CHECK(throws_any([&] { (void)ss::Record::decode(encoded, "0000000000009999"); }));
    }
    CHECK(ss::Record{true}.encode("id") == "autogui-screensaver-v1\nid\n1\n");
    // corrupt_record_is_not_silently_accepted
    for (const char* text : {"", "true", "autogui-screensaver-v1\nid\n2\n",
                             "autogui-screensaver-v1\nid\n1\nextra", "autogui-screensaver-v2\nid\n1\n"}) {
        CHECK(throws_error([&] { (void)ss::Record::decode(text, "id"); }, ErrorCode::InvalidArgument));
    }
    // restores_only_the_change_owned_by_this_pause
    CHECK(ss::needs_restore(ss::Record{true}, false));
    CHECK(!ss::needs_restore(ss::Record{true}, true));
    CHECK(!ss::needs_restore(ss::Record{false}, false));
    CHECK(!ss::needs_restore(ss::Record{false}, true));
    // english_messages_have_no_cjk
    {
        namespace t = ss::text;
        std::vector<std::string> all{
            t::restore_failed(false, "e", "j"), t::pause_finished(false), t::restored_from_record(false),
            t::nothing_to_restore(false), t::enabled(false, true), t::running(false, false),
            t::timeout(false, 600), t::secure(false, true), t::desktop(false, std::string("Default")),
            t::desktop(false, std::nullopt, "x"), t::cursor(false, std::nullopt), t::cursor(false, 5U),
            t::none_running(false), t::ended_by_itself(false), t::stopped(false),
        };
        for (auto& line : t::pause_started(false, 5, true, "j")) {
            all.push_back(line);
        }
        for (const auto p : {t::Pause::Running, t::Pause::Pending, t::Pause::Inactive}) {
            all.push_back(t::pause_state(false, p));
        }
        // Any byte >= 0xE2 starts a code point >= U+2000 in UTF-8; CJK
        // (> U+2E80) always does.
        const auto cjk = [](const std::string& s) {
            return std::any_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) >= 0xE2; });
        };
        for (const auto& line : all) {
            CHECK_MSG(!cjk(line), line);
        }
        CHECK(cjk(t::stopped(true)));
        CHECK(t::cursor(false, 5U) ==
              "Desktop cursor access: unavailable (Windows error 5); sign-in is still required if locked.");
        CHECK(t::pause_started(false, 5, true, "j")[1] == "Originally enabled: true; recovery record: j");
    }
}

// A fake Win32 platform: settings in memory, the named mutex and resume
// event shared by every handle (like named kernel objects), a fake clock
// that advances when the code waits. Thread-safe: the pause runs on a
// worker thread.
class FakePlatform final : public ss::Platform {
  public:
    explicit FakePlatform(std::filesystem::path dir) : dir_(std::move(dir)) {}

    std::atomic<int> active{1};
    std::atomic<int> saver_running{0};
    std::atomic<int> set_calls{0};
    std::atomic<bool> retain{true};
    std::atomic<int> awake{0};
    std::atomic<int> close_posts{1};
    std::atomic<bool> re_enable_during_pause{false};

    std::int32_t setting(ss::Setting which) override {
        switch (which) {
        case ss::Setting::Active:
            if (re_enable_during_pause && awake > 0 && set_calls > 0) {
                active = 1;
            }
            return active;
        case ss::Setting::Running:
            return saver_running;
        case ss::Setting::Timeout:
            return 600;
        case ss::Setting::Secure:
            return 0;
        }
        return 0;
    }
    void set_active(bool enabled) override {
        ++set_calls;
        if (retain) {
            active = enabled ? 1 : 0;
        }
    }
    std::string logon() override { return "0000000000001234-00000000deadbeef"; }
    std::filesystem::path local_app_data() override { return dir_; }

    class Lock final : public Handle {
      public:
        explicit Lock(FakePlatform& p) : p_(p) {}
        ~Lock() override {
            const std::lock_guard g(p_.m_);
            p_.locked_ = false;
            p_.cv_.notify_all();
        }

      private:
        FakePlatform& p_;
    };
    std::unique_ptr<Handle> lock(const std::string&, std::chrono::milliseconds wait) override {
        std::unique_lock g(m_);
        if (!cv_.wait_for(g, wait, [this] { return !locked_; })) {
            return nullptr;
        }
        locked_ = true;
        return std::make_unique<Lock>(*this);
    }
    class Event final : public Signal {
      public:
        explicit Event(FakePlatform& p) : p_(p) {}
        void set() override {
            const std::lock_guard g(p_.m_);
            p_.signalled_ = true;
        }
        bool wait(std::chrono::milliseconds wait) override {
            {
                const std::lock_guard g(p_.m_);
                if (p_.signalled_) {
                    p_.signalled_ = false;
                    return true;
                }
                p_.clock_ += wait;
            }
            std::this_thread::sleep_for(1ms);
            return false;
        }

      private:
        FakePlatform& p_;
    };
    std::unique_ptr<Signal> resume_signal(const std::string&) override { return std::make_unique<Event>(*this); }
    class Awake final : public Handle {
      public:
        explicit Awake(FakePlatform& p) : p_(p) { ++p_.awake; }
        ~Awake() override { --p_.awake; }

      private:
        FakePlatform& p_;
    };
    std::unique_ptr<Handle> keep_display_awake() override { return std::make_unique<Awake>(*this); }
    std::string input_desktop() override { return "Default"; }
    std::optional<std::uint32_t> cursor_error() override { return std::nullopt; }
    CloseResult close_saver_windows() override {
        CloseResult r;
        r.posted = close_posts;
        if (r.posted > 0) {
            saver_running = 0;
        }
        return r;
    }
    std::chrono::steady_clock::time_point now() override {
        const std::lock_guard g(m_);
        return clock_;
    }
    void sleep(std::chrono::milliseconds d) override {
        const std::lock_guard g(m_);
        clock_ += d;
    }
    void diagnostic(const std::string& line) override {
        const std::lock_guard g(m_);
        diagnostics_.push_back(line);
    }
    std::vector<std::string> diagnostics() {
        const std::lock_guard g(m_);
        return diagnostics_;
    }
    std::filesystem::path journal() const {
        return dir_ / "autogui" / "screensaver-pause-0000000000001234-00000000deadbeef.state";
    }

  private:
    std::filesystem::path dir_;
    std::mutex m_;
    std::condition_variable cv_;
    bool locked_{false};
    bool signalled_{false};
    std::chrono::steady_clock::time_point clock_{};
    std::vector<std::string> diagnostics_;
};

std::filesystem::path scratch_dir(const char* name) {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    auto dir = std::filesystem::path(exe).parent_path() / "screensaver-scratch" / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

struct SaverFixture {
    std::shared_ptr<FakePlatform> platform;
    std::optional<Fixture> f;
    explicit SaverFixture(const char* name) : platform(std::make_shared<FakePlatform>(scratch_dir(name))) {
        f.emplace();
        parity::screensaver_state(f->session).platform = platform;
    }
    parity::ToolResult call(const json& args, const parity::Check& check = ok_check) {
        return parity::call_screensaver(f->session, "screensaver", args, check);
    }
    parity::ScreensaverState& state() { return parity::screensaver_state(f->session); }
};

bool wait_until(const std::function<bool()>& done) {
    for (int i = 0; i < 500; ++i) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return done();
}

void screensaver_tool_tests() {
    // Argument decoding and validation, before anything touches the platform.
    {
        SaverFixture s("args");
        CHECK(throws_error([&] { (void)s.call(json{{"action", "pause"}, {"seconds", 0}}); },
                           ErrorCode::InvalidArgument, "seconds must be 1..86400"));
        CHECK(throws_error([&] { (void)s.call(json{{"action", "pause"}, {"seconds", 86401}}); },
                           ErrorCode::InvalidArgument, "seconds must be 1..86400"));
        CHECK(throws_error([&] { (void)s.call(json{{"action", "status"}, {"seconds", 5}}); },
                           ErrorCode::InvalidArgument, "screensaver status|pause [seconds]|resume|stop"));
        CHECK(throws_error([&] { (void)s.call(json{{"action", "disable"}}); }, ErrorCode::InvalidArgument,
                           "screensaver status|pause [seconds]|resume|stop"));
        CHECK(throws_decode([&] { (void)s.call(json{{"action", "status"}, {"bogus", 1}}); },
                            "invalid tool arguments: unknown field `bogus`, expected `action` or `seconds`"));
        CHECK(throws_decode([&] { (void)s.call(json::object()); }, "invalid tool arguments: missing field `action`"));
        CHECK(throws_decode([&] { (void)s.call(json{{"action", "pause"}, {"seconds", -5}}); },
                            "invalid tool arguments: invalid value: integer `-5`, expected u64"));
        CHECK(s.platform->set_calls == 0 && s.platform->active == 1);
    }
    // status (read-only) text, exactly the CLI's stdout.
    {
        SaverFixture s("status");
        const auto r = s.call(json{{"action", "status"}});
        CHECK(r.data["action"] == "status");
        CHECK(r.data["status_text"] ==
              "Screen saver enabled: true\nRunning now: false\nIdle timeout (s): 600\n"
              "Sign-in required on resume: false\nInput desktop: Default\n"
              "Desktop cursor access: available\nTool pause: not active");
        // An unfinished record from an earlier pause is reported as pending.
        std::filesystem::create_directories(s.platform->journal().parent_path());
        std::ofstream(s.platform->journal()) << ss::Record{true}.encode(s.platform->logon());
        const auto pending = s.call(json{{"action", "status"}});
        CHECK(pending.data["status_text"].get<std::string>().ends_with(
            "Tool pause: unfinished recovery record; run screensaver resume"));
        // A corrupt record fails status with the CLI's stderr as an Input error.
        std::ofstream(s.platform->journal()) << "garbage";
        CHECK(throws_error([&] { (void)s.call(json{{"action", "status"}}); }, ErrorCode::Input,
                           "Error: invalid argument: invalid screensaver recovery record; preserve it "
                           "for manual recovery\nRun 'cppautogui-control --help' (or '<command> --help')."));
        // A pending pause blocks a new one (helper fails to start).
        std::ofstream(s.platform->journal()) << ss::Record{true}.encode(s.platform->logon());
        CHECK(throws_error([&] { (void)s.call(json{{"action", "pause"}}); }, ErrorCode::Input,
                           "pause helper did not start; see stderr and screensaver status"));
        const auto d = s.platform->diagnostics();
        CHECK(d.size() == 2 && d[0].find("unfinished screensaver recovery record") != std::string::npos);
        CHECK(d.size() == 2 && d[1] == "pause helper failed; run screensaver resume after unlocking Windows");
        CHECK(s.platform->active == 1 && s.platform->set_calls == 0);
        // resume recovers the record (enabled already true: nothing to change).
        const auto resumed = s.call(json{{"action", "resume"}});
        CHECK(resumed.data["status_text"] ==
              "Original settings restored from the pause record.\nScreen saver enabled: true");
        CHECK(!std::filesystem::exists(s.platform->journal()));
    }
    // pause: owned by the session, disables, journal; restored when the
    // session ends (RAII), display-awake released.
    {
        SaverFixture s("pause");
        const auto r = s.call(json{{"action", "pause"}, {"seconds", 600}});
        CHECK(r.data == json::parse(R"({"paused":true,"seconds":600,"restore":"timer, resume, or MCP disconnection"})"));
        CHECK(s.platform->active == 0);
        CHECK(std::filesystem::exists(s.platform->journal()));
        CHECK(s.platform->awake == 1);
        CHECK(s.state().pause && s.state().pause->running());
        CHECK(throws_error([&] { (void)s.call(json{{"action", "pause"}}); }, ErrorCode::InvalidArgument,
                           "this session already owns a pause; resume first"));
        const auto status = s.call(json{{"action", "status"}});
        CHECK(status.data["status_text"].get<std::string>().find("Screen saver enabled: false\n") == 0);
        CHECK(status.data["status_text"].get<std::string>().ends_with("Tool pause: running"));
        s.f.reset(); // MCP disconnection
        CHECK(s.platform->active == 1);
        CHECK(!std::filesystem::exists(s.platform->journal()));
        CHECK(s.platform->awake == 0);
        CHECK(s.platform->diagnostics().empty());
    }
    // resume ends this session's pause through the resume event.
    {
        SaverFixture s("resume");
        (void)s.call(json{{"action", "pause"}});
        CHECK(s.platform->active == 0);
        const auto r = s.call(json{{"action", "resume"}});
        CHECK(r.data["action"] == "resume");
        CHECK(r.data["status_text"] ==
              "No pending pause record; any running pause has ended.\nScreen saver enabled: true");
        CHECK(!s.state().pause.has_value());
        CHECK(s.platform->active == 1 && s.platform->awake == 0);
        // A fresh pause is allowed again.
        (void)s.call(json{{"action", "pause"}, {"seconds", 5}});
        CHECK(s.platform->active == 0);
    }
    // A pause that found the setting off does not turn it on at the end.
    {
        SaverFixture s("off");
        s.platform->active = 0;
        (void)s.call(json{{"action", "pause"}});
        CHECK(s.platform->set_calls == 0);
        s.f.reset();
        CHECK(s.platform->active == 0 && s.platform->set_calls == 0);
        CHECK(!std::filesystem::exists(s.platform->journal()));
    }
    // The timer ends the pause and restores; the finished lease no longer
    // blocks a new pause.
    {
        SaverFixture s("timer");
        (void)s.call(json{{"action", "pause"}, {"seconds", 1}});
        CHECK(wait_until([&] { return !s.state().pause->running(); }));
        CHECK(s.platform->active == 1 && !std::filesystem::exists(s.platform->journal()));
        (void)s.call(json{{"action", "pause"}, {"seconds", 1}});
        CHECK(s.state().pause->running() || s.platform->active == 1);
        s.f.reset();
        CHECK(s.platform->diagnostics().empty());
    }
    // Re-enabled externally: the pause ends with an error, the journal is
    // cleared without turning the setting off again.
    {
        SaverFixture s("external");
        (void)s.call(json{{"action", "pause"}});
        s.platform->re_enable_during_pause = true;
        CHECK(wait_until([&] { return !s.state().pause->running(); }));
        CHECK(s.platform->active == 1 && !std::filesystem::exists(s.platform->journal()));
        const auto d = s.platform->diagnostics();
        CHECK(!d.empty() && d[0].find("screensaver was re-enabled externally; pause ended") != std::string::npos);
        s.platform->re_enable_during_pause = false;
        (void)s.call(json{{"action", "pause"}}); // drops the failed lease first
        const auto d2 = s.platform->diagnostics();
        CHECK(d2.size() == 2 && d2[1] == "pause helper failed; run screensaver resume after unlocking Windows");
        CHECK(s.platform->active == 0);
    }
    // Windows does not retain the change: the pause never starts; nothing
    // is left behind.
    {
        SaverFixture s("retain");
        s.platform->retain = false;
        CHECK(throws_error([&] { (void)s.call(json{{"action", "pause"}}); }, ErrorCode::Input,
                           "pause helper did not start"));
        CHECK(!s.state().pause.has_value());
        CHECK(!std::filesystem::exists(s.platform->journal()));
        const auto d = s.platform->diagnostics();
        CHECK(!d.empty() && d[0] == "Error: permission denied: Windows did not retain the requested "
                                    "screensaver state\nRun 'cppautogui-control doctor' to check the environment.");
    }
    // Cancellation during startup drops the lease and restores.
    {
        SaverFixture s("cancel");
        int calls = 0;
        CHECK(throws_error([&] {
            (void)s.call(json{{"action", "pause"}}, [&] {
                if (++calls == 2) {
                    throw parity::cancelled();
                }
            });
        }, ErrorCode::Cancelled));
        CHECK(!s.state().pause.has_value());
        CHECK(s.platform->active == 1 && !std::filesystem::exists(s.platform->journal()));
        // Cancelled before start: nothing happens at all.
        CHECK(throws_error([&] { (void)s.call(json{{"action", "pause"}}, [] { throw parity::cancelled(); }); },
                           ErrorCode::Cancelled));
        CHECK(s.platform->set_calls == 2); // only the first attempt's off + on
    }
    // stop: nothing running; closes a running saver; refuses without one.
    {
        SaverFixture s("stop");
        CHECK(s.call(json{{"action", "stop"}}).data["status_text"] ==
              "No screen saver is running.\nInput desktop: Default\nDesktop cursor access: available");
        s.platform->saver_running = 1;
        CHECK(s.call(json{{"action", "stop"}}).data["status_text"] ==
              "Screen saver stopped; the auto-start setting is unchanged.\nInput desktop: Default\n"
              "Desktop cursor access: available");
        s.platform->saver_running = 1;
        s.platform->close_posts = 0;
        CHECK(throws_error([&] { (void)s.call(json{{"action", "stop"}}); }, ErrorCode::Input,
                           "Error: permission denied: no identifiable .scr window on Screen-saver desktop; "
                           "dismiss it manually\nRun 'cppautogui-control doctor' to check the environment."));
        CHECK(s.platform->set_calls == 0);
    }
    // Emergency stop (rules applied by Session::call): pause and stop are
    // refused; status and resume still run (here they reach the dispatcher,
    // which does not yet route screensaver, instead of failing as stopped).
    {
        Fixture f;
        f.stop.trip();
        for (const char* action : {"pause", "stop"}) {
            CHECK_MSG(throws_error([&] { (void)f.session.call("screensaver", json{{"action", action}}); },
                                   ErrorCode::Stopped),
                      action);
        }
        for (const char* action : {"status", "resume"}) {
            bool stopped = false;
            try {
                (void)f.session.call("screensaver", json{{"action", action}, {"bogus", 1}});
            } catch (const Error& e) {
                stopped = e.code() == ErrorCode::Stopped;
            } catch (...) {
            }
            CHECK_MSG(!stopped, action);
        }
        CHECK(throws_error([&] { (void)f.session.call("run", json::object()); }, ErrorCode::Stopped));
        CHECK(!throws_error([&] { (void)f.session.call("wait_change", json::object()); }, ErrorCode::Stopped));
    }
    // Live, read-only: the real status query (reads settings and briefly
    // takes the per-logon pause mutex, exactly like `screensaver status`).
    {
        std::string out;
        try {
            ss::status(*ss::windows_platform(), out);
            CHECK(out.find("Screen saver enabled: ") == 0);
            CHECK(out.find("Tool pause: ") != std::string::npos);
            std::printf("live status:\n%s", out.c_str());
        } catch (const std::exception& e) {
            std::printf("live status unavailable: %s\n", e.what());
        }
    }
    std::error_code ignored;
    std::filesystem::remove_all(scratch_dir("args").parent_path(), ignored);
}

} // namespace

int main() {
    diff_tests();
    change_tests();
    call_change_tests();
    batch_tests();
    command_tests();
    screensaver_tool_tests();
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
