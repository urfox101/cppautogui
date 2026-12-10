#include "catalog.hpp"
#include "parity/argument_redaction.hpp"
#include "parity/capture_tools.hpp"
#include "parity/cua_recording.hpp"
#include "parity/cua_tools.hpp"
#include "parity/keyboard_tools.hpp"
#include "parity/stop_release_watcher.hpp"
#include "parity/uia_client.hpp"
#include "visual_session.hpp"

#include <autogui/action_log.hpp>
#include <autogui/backend.hpp>
#include <autogui/keys.hpp>
#include <autogui/mcp_session.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using nlohmann::json;
using cppautogui::native::VisualSession;
namespace parity = cppautogui::native::parity;

constexpr int screen_width = 641;
constexpr int screen_height = 479;
constexpr std::intptr_t synthetic_handle = -143;
constexpr std::string_view synthetic_target = "historical-property-window";
autogui::FakeBackend* visual_backend{};
unsigned activation_attempts = 0;

void require(bool condition, std::string message) {
    if (!condition) throw std::runtime_error(std::move(message));
}

json ok(VisualSession& session, const std::string& tool, const json& arguments = json::object()) {
    const auto result = session.call(tool, arguments);
    require(result.at("isError") == false, tool + " unexpectedly failed: " + result.dump());
    return result.at("structuredContent");
}

void rejects(VisualSession& session, const std::string& tool, const json& arguments) {
    const auto result = session.call(tool, arguments);
    require(result.at("isError") == true, tool + " unexpectedly succeeded: " + arguments.dump());
    require(result.at("structuredContent").at("code") == "invalid_argument",
            tool + " expected invalid_argument: " + result.dump());
}

class TemporaryDirectory {
  public:
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto root = std::filesystem::temp_directory_path();
        for (int index = 0; index < 100; ++index) {
            path = root / ("cppautogui-history-" + std::to_string(stamp) + "-" + std::to_string(index));
            if (std::filesystem::create_directory(path)) return;
        }
        throw std::runtime_error("could not allocate an isolated property-test directory");
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    ~TemporaryDirectory() {
        std::error_code error;
        // These tests create only regular log files in the directory they own.
        for (std::filesystem::directory_iterator it(path, error), end; !error && it != end;
             it.increment(error)) {
            if (it->is_regular_file(error)) std::filesystem::remove(it->path(), error);
        }
        std::filesystem::remove(path, error);
    }

    std::filesystem::path path;
};

std::vector<json> read_rows(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    require(input.is_open(), "missing JSONL file: " + file.string());
    std::vector<json> rows;
    for (std::string line; std::getline(input, line);) rows.push_back(json::parse(line));
    require(input.eof(), "could not read the whole JSONL file");
    return rows;
}

// PR #6: arbitrary nonempty combinations of buttons must survive errors from
// either dispatcher and remain releasable once by the owning connection.
void unrelated_failures_preserve_holds() {
    constexpr std::array names{"left", "right", "middle"};
    for (unsigned mask = 1; mask < (1U << names.size()); ++mask) {
        visual_backend = nullptr;
        VisualSession session;
        require(visual_backend != nullptr, "VisualSession must use the fake backend");
        const auto begin = visual_backend->events().size();
        std::vector<std::string> expected;
        for (unsigned index = 0; index < names.size(); ++index) {
            if (!(mask & (1U << index))) continue;
            expected.emplace_back(names[index]);
            require(ok(session, "mouse_down", {{"button", names[index]}}).at("held_buttons") == expected,
                    "ledger did not register every held button");
        }
        for (const auto& [tool, args] : std::array<std::pair<const char*, json>, 4>{{
                 {"screen_size", {{"unexpected", mask}}},
                 {"cursor_position", {{"unexpected", mask}}},
                 {"get_window_state", {{"target", "stale-test-target"}}},
                 {"mouse_up", {{"button", "unsupported-test-button"}}},
             }}) {
            rejects(session, tool, args);
            require(visual_backend->events().size() == begin + expected.size(),
                    "unrelated failure generated an input event: " + std::string(tool));
        }
        for (const auto& name : expected) rejects(session, "mouse_down", {{"button", name}});
        const auto release = ok(session, "release_inputs");
        require(release.at("released_buttons") == expected && release.at("held_buttons").empty(),
                "the held-button ledger diverged from backend ownership");
        require(ok(session, "release_inputs").at("released_buttons").empty(), "release was not idempotent");
        require(visual_backend->events().size() == begin + 2 * expected.size(),
                "each accepted button down must have one release");
    }
}

// PRs #2, #3 and #6: test pixel-center mapping through the real legacy RPC
// route, single use, and retirement when window-state capture is attempted.
void capture_proofs_are_bounded_and_retired() {
    std::vector<int> widths{256, 257, 319, 640, 641, 642, 800, 16384};
    for (int w = 258; w <= 272; ++w) widths.push_back(w);
    for (int w = 636; w <= 640; ++w) widths.push_back(w);
    for (const int max_width : widths) {
        visual_backend = nullptr;
        VisualSession session;
        require(visual_backend != nullptr, "VisualSession must use the fake backend");
        const auto capture = [&](int width) { return ok(session, "capture", {{"max_width", width}}); };
        auto proof = capture(max_width);
        const int width = proof.at("image").at("width");
        const int height = proof.at("image").at("height");
        require(width == std::min(max_width, screen_width), "unexpected legacy downscale width");

        const auto move = [&](int x, int y) {
            return json{{"capture_id", proof.at("capture_id")}, {"x", x}, {"y", y}};
        };
        const auto in_pixel = [](int encoded, int actual, int from, int to) {
            const auto center = (2LL * encoded + 1) * to;
            return actual >= 0 && actual < to && 2LL * actual * from <= center
                && center < 2LL * (actual + 1) * from;
        };
        for (const autogui::Point point : {autogui::Point{0, height / 2}, autogui::Point{width - 1, height / 2},
                                           autogui::Point{width / 2, 0}, autogui::Point{width / 2, height - 1}}) {
            ok(session, "pointer_move", move(point.x, point.y));
            const auto actual = visual_backend->mouse_pos();
            require(in_pixel(point.x, actual.x, width, screen_width)
                    && in_pixel(point.y, actual.y, height, screen_height),
                    "pointer move did not preserve the encoded pixel center");
            const auto previous = visual_backend->events();
            rejects(session, "pointer_move", move(point.x, point.y));
            require(visual_backend->events() == previous, "replayed proof reached the input backend");
            proof = capture(max_width);
        }
        for (const autogui::Point outside : {autogui::Point{-1, 0}, autogui::Point{width, 0},
                                             autogui::Point{0, -1}, autogui::Point{0, height}}) {
            const auto previous = visual_backend->events();
            rejects(session, "pointer_move", move(outside.x, outside.y));
            rejects(session, "pointer_move", move(1, 1));
            require(visual_backend->events() == previous, "invalid attempt leaked input or a usable proof");
            proof = capture(max_width);
        }

        // Validation rejects stale targets before any Win32 activation. The
        // VisualSession routing contract still retires the other route's proof.
        rejects(session, "get_window_state", {{"target", "stale-test-target"}});
        const auto previous = visual_backend->events();
        rejects(session, "pointer_move", move(5, 5));
        require(visual_backend->events() == previous, "window-state attempt left a usable legacy proof");
    }
}

// PR #6: exhaust every legacy/parity combination through four flattened
// steps, then add a nested legacy batch and structured parity controls.
void recordings_have_one_row_per_call_and_actual_depth() {
    TemporaryDirectory directory;
    visual_backend = nullptr;
    VisualSession session;
    require(visual_backend != nullptr, "VisualSession must use the fake backend");
    ok(session, "start_recording", {{"directory", directory.path.string()}});
    using ExpectedRow = std::pair<std::string, std::size_t>;
    std::vector<ExpectedRow> expected;
    for (unsigned length = 1; length <= 4; ++length) {
        for (unsigned mask = 0; mask < (1U << length); ++mask) {
            auto steps = json::array();
            for (unsigned index = 0; index < length; ++index) {
                const char* tool = mask & (1U << index) ? "cursor_position" : "screen_size";
                steps.push_back({{"tool", tool}});
                expected.emplace_back(tool, 1);
            }
            ok(session, "run", {{"steps", steps}});
            expected.emplace_back("run", 0);
        }
    }
    ok(session, "run", {{"steps", json::array({
        {{"tool", "run"}, {"steps", json::array({{{"tool", "screen_size"}}, {{"tool", "cursor_position"}}})}},
        {{"tool", "cursor_position"}},
    })}});
    expected.insert(expected.end(), {{"screen_size", 2}, {"cursor_position", 2}, {"run", 1},
                                     {"cursor_position", 1}, {"run", 0}});
    ok(session, "run", {{"steps", json::array({{{"tool", "cursor_position"}, {"arguments", json::object()}}})},
                        {"settle_ms", 0}});
    expected.insert(expected.end(), {{"cursor_position", 1}, {"run", 0}});
    ok(session, "cursor_position");
    expected.emplace_back("cursor_position", 0);
    ok(session, "stop_recording");

    const auto rows = read_rows(directory.path / "trajectory.jsonl");
    require(rows.size() == expected.size(), "missing or duplicate trajectory rows");
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& [tool, depth] = expected[i];
        require(rows[i].at("seq") == i + 1 && rows[i].at("tool") == tool && rows[i].at("depth") == depth
                && rows[i].at("ok") == true, "trajectory disagrees at sequence " + std::to_string(i + 1));
    }
    std::cout << rows.size() << " exact trajectory rows\n";
}

// Shared action/trajectory sanitizer must measure Unicode scalars, preserve
// allowed fields, and discard undeclared values recursively for both shapes.
void recording_uses_the_action_log_redaction_domain() {
    const auto& legacy = cppautogui::native::tool_catalog();
    const auto& catalog = parity::cua_recording::recording_catalog();
    const std::array tokens{std::string("x"), std::string("\xE6\xB8\xAC"),
                            std::string("\xF0\x9F\x99\x82"), std::string("\n"), std::string("\0", 1)};
    for (std::size_t count = 0; count <= 64; ++count) {
        std::string text;
        for (std::size_t i = 0; i < count; ++i) text += tokens[(count + i) % tokens.size()];
        const auto masked = "[" + std::to_string(count) + " chars]";
        for (const bool flattened : {false, true}) {
            json tool{{"tool", "type_text"}};
            const json secret{{"text", text}, {"discard_test_field", "test-only"}};
            if (flattened) tool.update(secret);
            else tool["arguments"] = secret;
            const json input{{"steps", json::array({tool})}};
            const json expected{{"steps", json::array({{{"tool", "type_text"}, {"arguments", {{"text", masked}}}}})}};
            require(parity::redact_tool_arguments("run", input, catalog, &legacy) == expected,
                    "shared sanitizer changed an allowed field or retained an undeclared one");
            parity::cua_recording::Entry entry;
            entry.tool = "run";
            entry.arguments = input;
            const auto line = parity::cua_recording::trajectory_text(entry, &legacy);
            require(std::count(line.begin(), line.end(), '\n') == 1
                    && json::parse(line).at("arguments") == expected,
                    "recording applied a different sanitizer or emitted extra lines");
        }
        require(parity::cua_recording::redact_result("clipboard_read", {{"text", text}})
                    == json{{"text", masked}}, "clipboard result leaked raw text");
    }
}

// Exercise the archive actually linked by this distribution, with no Win32
// input. Results here say nothing about which archived commit built it.
void sdk_review_regressions() {
    auto fake = std::make_unique<autogui::FakeBackend>(screen_width, screen_height);
    auto* backend = fake.get();
    backend->set_pos({100, 100});
    autogui::AutoGui gui(std::move(fake));
    gui.settings_mut().pause = std::chrono::milliseconds{0};
    autogui::stop::StopLatch stop;
    autogui::McpSession session(gui, stop);
    for (int i = 1; i <= 18; ++i) {
        const auto input = json{{"value", std::string(static_cast<std::size_t>(i), 'a')}, {"i", i}}.dump();
        const auto line = autogui::ActionLogger::format_entry("2026-12-06T00:00:00Z", 1, "screen_size",
                                                             input + " []", false);
        const auto row = json::parse(line);
        require(row.at("args").contains("_raw_invalid_json"), "archive accepted a non-object log fragment");

        const auto cap = json::parse(session.call_tool("capture"));
        auto drag = json{{"capture_id", cap.at("capture_id")}, {"x1", i}, {"y1", 1},
                         {"x2", screen_width + i}, {"y2", 1}};
        const auto events = backend->events();
        bool rejected = false;
        try {
            (void)session.call_tool("drag", drag.dump());
        } catch (const autogui::Error& error) {
            rejected = error.code() == autogui::ErrorCode::InvalidArgument;
        }
        require(rejected && backend->events() == events, "archive accepted an out-of-bounds drag endpoint");

        const auto step = json{{"tool", "pointer_move"}, {"capture_id", "$last"}, {"x", i + 5}, {"y", i + 8},
                               {"a_note", json{{"x", screen_width}, {"y", screen_height}}}};
        const auto args = json{{"steps", json::array({{{"tool", "capture"}}, step})}};
        const auto run = json::parse(session.call_tool("run", args.dump()));
        require(run.at("results").size() == 2 && backend->mouse_pos() == autogui::Point{i + 5, i + 8}
                && session.run_depth() == 0, "archive batch did not resolve last capture or took a nested coordinate");
    }
}

void sdk_overlay_cleanup_runs_on_failure_or_stop() {
    using namespace std::chrono;
    for (int kind = 0; kind < 3; ++kind) {
        TemporaryDirectory directory;
        autogui::AutoGui gui(std::make_unique<autogui::FakeBackend>(screen_width, screen_height));
        autogui::stop::StopLatch stop;
        autogui::ActionLogger logger(directory.path, 30, [] { return system_clock::time_point{}; });
        unsigned clock_reads = 0;
        autogui::McpSession session(gui, stop, &logger, [&]() -> steady_clock::time_point {
            // The second clock read is after dispatch, inside the guarded scope.
            if (++clock_reads == 2) {
                if (kind == 0) throw std::runtime_error("synthetic runtime failure");
                if (kind == 1) throw 42;
                stop.trip();
            }
            return {};
        });
        bool propagated = false;
        try {
            (void)session.call_tool("screen_size");
            propagated = kind == 2;
        } catch (const std::runtime_error& error) {
            propagated = kind == 0 && std::string_view(error.what()) == "synthetic runtime failure";
        } catch (int marker) {
            propagated = kind == 1 && marker == 42;
        }
        require(propagated && !session.overlay_notice().is_active(),
                "archive did not preserve the outcome or close the overlay state");
        auto file = std::filesystem::directory_iterator(directory.path);
        require(file != std::filesystem::directory_iterator{}, "archive did not log the call outcome");
        const auto rows = read_rows(file->path());
        require(rows.size() == 1 && rows[0].at("ok") == (kind == 2),
                "archive dropped or mislabeled the call outcome");
        if (kind != 2) require(rows[0].at("error_code") == "internal", "archive error code was lost");
    }
}

// A latch trip must release every owned button even without another MCP call.
// The waiter is only a timeout bound; completion is signaled by the release.
void watcher_releases_each_nonempty_hold_set() {
    using namespace std::chrono_literals;
    constexpr std::array names{"left", "right", "middle"};
    for (unsigned mask = 1; mask < (1U << names.size()); ++mask) {
        auto fake = std::make_unique<autogui::FakeBackend>(screen_width, screen_height);
        auto* backend = fake.get();
        backend->set_pos({100, 100});
        autogui::AutoGui gui(std::move(fake));
        gui.settings_mut().pause = 0ms;
        autogui::stop::StopLatch stop;
        parity::Session session(gui, stop);
        parity::cua_set_release_backend(session, *backend);
        std::size_t count = 0;
        for (unsigned index = 0; index < names.size(); ++index) {
            if (mask & (1U << index)) {
                (void)session.call("mouse_down", {{"button", names[index]}});
                ++count;
            }
        }
        std::promise<void> released;
        auto completed = released.get_future();
        std::atomic<unsigned> release_calls{0};
        {
            parity::StopReleaseWatcher watcher([&] { return stop.tripped(); }, [&] {
                parity::cua_release_held_inputs(session);
                if (++release_calls == 1) released.set_value();
            }, 1ms);
            stop.trip();
            require(completed.wait_for(2s) == std::future_status::ready,
                    "watcher waited for another RPC to release held input");
            require(backend->events().size() == count * 2, "watcher did not release every held button");
        }
        const auto after_release = session.call("release_inputs", json::object());
        require(after_release.data.at("held_buttons").empty() && release_calls == 1
                && backend->events().size() == count * 2, "stop backstop released buttons twice");
    }
}

void foreground_denial_is_shared_and_precedes_key_input() {
    visual_backend = nullptr;
    VisualSession session;
    require(visual_backend != nullptr, "VisualSession must use the fake backend");
    const auto before = visual_backend->events();
    // Every key name in the generated domain that the shared normalizer accepts
    // must take the activation path first (round 2: previously five keys).
    std::vector<std::string> domain{"shift", "ctrl", "alt", "win", "enter", "esc", "tab", "space", "backspace",
                                    "delete", "up", "down", "left", "right", "home", "end", "pageup", "pagedown",
                                    "ctrlright", "altright", "shiftright", "control", "return", "escape"};
    for (char c = 'a'; c <= 'z'; ++c) domain.emplace_back(1, c);
    for (char c = '0'; c <= '9'; ++c) domain.emplace_back(1, c);
    for (int n = 1; n <= 24; ++n) domain.push_back("f" + std::to_string(n));
    std::size_t accepted = 0;
    for (const auto& key : domain) {
        if (!autogui::keys::normalize(key)) continue;
        ++accepted;
        const auto calls = activation_attempts;
        const auto result = session.call("key_down", {{"target", synthetic_target}, {"key", key}});
        require(result.at("isError") == true && activation_attempts == calls + 1
                && result.at("structuredContent").at("code") == "permission_denied",
                "key_down bypassed the shared foreground activation path");
        require(visual_backend->events() == before, "foreground denial produced key events");
    }
    require(accepted >= 70, "key domain shrank: " + std::to_string(accepted));
    std::cout << accepted << " key_down names\n";
}

// Exercise the current production UIA worker with a controllably blocked
// stand-in for COM. The private SDK snapshot worker cannot be injected.
void uia_deadline_can_abandon_a_blocked_worker() {
    using namespace std::chrono_literals;
    struct Fake {};
    for (const auto deadline : {10ms, 20ms, 30ms, 40ms, 50ms, 60ms, 70ms, 80ms, 90ms, 100ms, 110ms, 120ms}) {
        parity::uia::Worker<Fake> worker{[] { return std::make_unique<Fake>(); }};
        auto began = std::make_shared<std::atomic<bool>>(false);
        auto began_acting = std::make_shared<std::promise<bool>>();
        auto observed_act = began_acting->get_future();
        std::promise<void> unblock;
        const auto gate = unblock.get_future().share();
        bool timely_error = false;
        const auto start = std::chrono::steady_clock::now();
        try {
            (void)worker.run<int>(deadline, {}, [began, began_acting, gate](Fake&, autogui::CancelToken& token) {
                began->store(true);
                (void)gate.wait_for(2s); // ensures a broken worker cannot hang the suite
                began_acting->set_value(token.try_begin_act());
                return 0;
            });
        } catch (const autogui::Error& error) {
            timely_error = error.code() == autogui::ErrorCode::Uia
                && std::chrono::steady_clock::now() - start < 1s;
        }
        unblock.set_value();
        require(timely_error && began->load() && !worker.running(),
                "UIA deadline did not return while an actually running job remained blocked");
        require(observed_act.wait_for(2s) == std::future_status::ready && !observed_act.get(),
                "abandoned UIA job crossed its cancellation boundary");
        require(worker.run<int>(1s, {}, [](Fake&, autogui::CancelToken&) { return 37; }) == 37,
                "UIA worker could not restart after a timeout");
    }
}

void key_chord_permutations_are_reserved() {
    for (const auto* control : {"ctrl", "ctrlright", "control"}) {
        for (const auto* alt : {"alt", "altright"}) {
            std::array order{0, 1, 2};
            const std::array<std::string, 3> keys{control, alt, "f12"};
            do {
                std::vector chord{keys[order[0]], keys[order[1]], keys[order[2]], std::string("shift")};
                require(autogui::McpSession::is_forbidden_stop_hotkey(chord)
                        && parity::keyboard::is_stop_chord(chord), "reserved chord accepted by one route");
                chord.erase(std::find(chord.begin(), chord.end(), "f12"));
                require(!autogui::McpSession::is_forbidden_stop_hotkey(chord)
                        && !parity::keyboard::is_stop_chord(chord), "incomplete chord unexpectedly reserved");
            } while (std::next_permutation(order.begin(), order.end()));
        }
    }
}

// Current rectangle clipping uses the same 64-bit boundary requirement as
// the old private matcher helper. The archived private symbol is not tested.
void intersection_respects_i32_boundaries() {
    constexpr auto min = std::numeric_limits<std::int32_t>::min();
    constexpr auto max = std::numeric_limits<std::int32_t>::max();
    constexpr std::array<std::int32_t, 6> origins{min, min + 1, -1, 0, max - 1, max};
    constexpr std::array<std::int32_t, 5> widths{-1, 0, 1, 2, max};
    for (const auto x : origins) for (const auto y : origins) {
        for (const auto a : widths) for (const auto b : widths) {
            const autogui::Rect left{x, x, a, a};
            const autogui::Rect right{y, y, b, b};
            const auto expected_begin = std::max(x, y);
            const auto expected_end = std::min(1LL * x + a, 1LL * y + b);
            const auto got = parity::intersect(left, right);
            require(got == parity::intersect(right, left), "rectangle intersection is not commutative");
            require(got.has_value() == (a > 0 && b > 0 && expected_begin < expected_end),
                    "rectangle intersection wrapped or accepted an empty rectangle");
            if (got) require(got->left == expected_begin && 1LL * got->left + got->width == expected_end
                             && got->top == got->left && got->height == got->width,
                             "rectangle intersection had incorrect boundaries");
        }
    }
}

} // namespace

// Route the production VisualSession backend factory to FakeBackend on this
// test binary only. The stand-in keeps desktop settings and input untouched.
extern "C" std::unique_ptr<autogui::Backend> history_fake_backend()
    asm("__wrap__ZN7autogui20make_default_backendEv");
extern "C" std::unique_ptr<autogui::Backend> history_fake_backend() {
    auto fake = std::make_unique<autogui::FakeBackend>(screen_width, screen_height);
    fake->set_pos({120, 125});
    fake->set_screen(autogui::Screenshot::solid(screen_width, screen_height, {16, 24, 32}));
    visual_backend = fake.get();
    return fake;
}

// MinGW linker seams for the foreground-denial property. All other target
// queries are left intact; no test can activate a real window through this binary.
#define HISTORY_TARGET_SYMBOL \
    "_ZNK10cppautogui6native6parity7Session6targetERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"
extern "C" autogui::Window history_real_target(const parity::Session&, const std::string&)
    asm("__real_" HISTORY_TARGET_SYMBOL);
extern "C" autogui::Window history_fake_target(const parity::Session&, const std::string&)
    asm("__wrap_" HISTORY_TARGET_SYMBOL);
extern "C" autogui::Window history_fake_target(const parity::Session& session, const std::string& target) {
    if (target == synthetic_target) return autogui::Window(synthetic_handle, 0, 0);
    return history_real_target(session, target);
}
extern "C" void history_deny_activation(parity::Session&, const autogui::Window&, const parity::Check&)
    asm("__wrap__ZN10cppautogui6native6parity7Session8activateERKN7autogui6WindowERKSt8functionIFvvEE");
extern "C" void history_deny_activation(parity::Session&, const autogui::Window& window,
                                          const parity::Check&) {
    require(window.hwnd() == synthetic_handle, "activation unexpectedly reached a real window reference");
    ++activation_attempts;
    throw autogui::Error(autogui::ErrorCode::PermissionDenied, "synthetic foreground denial");
}

int main() {
    const auto disabled = [](const char* name) {
        const char* value = std::getenv(name);
        return value && std::string_view(value) == "0";
    };
    if (!disabled("AUTOGUI_OVERLAY") || !disabled("AUTOGUI_ACTION_LOG")) {
        std::cerr << "set AUTOGUI_OVERLAY=0 and AUTOGUI_ACTION_LOG=0 for this isolated test\n";
        return 1;
    }
    for (const auto& [name, test] : std::array<std::pair<const char*, void (*)()>, 11>{{
             {"held-button powerset", unrelated_failures_preserve_holds},
             {"capture dimensions and boundaries", capture_proofs_are_bounded_and_retired},
             {"mixed-route trajectory traces", recordings_have_one_row_per_call_and_actual_depth},
             {"shared argument/result redaction", recording_uses_the_action_log_redaction_domain},
             {"shipped archive regressions", sdk_review_regressions},
             {"shipped archive overlay cleanup", sdk_overlay_cleanup_runs_on_failure_or_stop},
             {"watcher release powerset", watcher_releases_each_nonempty_hold_set},
             {"shared foreground denial", foreground_denial_is_shared_and_precedes_key_input},
             {"UIA deadline and worker replacement", uia_deadline_can_abandon_a_blocked_worker},
             {"reserved chord aliases and permutations", key_chord_permutations_are_reserved},
             {"i32 rectangle intersections", intersection_respects_i32_boundaries},
         }}) {
        try {
            test();
            std::cout << "PASS " << name << '\n';
        } catch (const std::exception& error) {
            std::cerr << "FAIL " << name << ": " << error.what() << '\n';
            return 1;
        }
    }
}
