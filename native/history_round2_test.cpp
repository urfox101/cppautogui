// Second round of regression properties (fixes after v0.5.1, PR #10).
//
// Every property is a fixed finite generator (exhaustive enumeration or a
// fixed-seed LCG) checked against a production entry point, with an
// independent oracle written here. Nothing sends input or touches the
// desktop: held-input tests use a recording backend, locate tests use
// in-memory frames, and the argument tests only supply inputs whose outcome
// is an argument error.
#include "parity/capture_tools.hpp"
#include "parity/cua_input.hpp"
#include "parity/cua_tools.hpp"
#include "parity/image_file.hpp"
#include "parity/locate_tools.hpp"
#include "parity/png_encoder.hpp"
#include "parity/pointer_tools.hpp"
#include "parity/session.hpp"
#include "capture.hpp"

#include <autogui/backend.hpp>
#include <autogui/gui.hpp>
#include <autogui/stop.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using nlohmann::json;
using autogui::Rect;
using autogui::Rgb;
using autogui::Screenshot;
namespace parity = cppautogui::native::parity;
namespace cua_input = cppautogui::native::parity::cua_input;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

struct Lcg {
    std::uint64_t state;
    std::uint32_t next() {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return static_cast<std::uint32_t>(state >> 33);
    }
    std::uint32_t below(std::uint32_t n) { return next() % n; }
};

// ---------------------------------------------------------------------------
// PR #10: exact locate stops early, but must classify every frame exactly as
// the full raster search followed by overlap suppression does.

const parity::LocateCheck no_check{};

std::vector<Rect> oracle_exact(const Screenshot& hay, const Screenshot& needle) {
    std::vector<Rect> kept;
    const int w = static_cast<int>(needle.width());
    const int h = static_cast<int>(needle.height());
    for (int y = 0; y + h <= static_cast<int>(hay.height()); ++y) {
        for (int x = 0; x + w <= static_cast<int>(hay.width()); ++x) {
            bool same = true;
            for (int j = 0; j < h && same; ++j)
                for (int i = 0; i < w && same; ++i) same = hay.get_pixel(x + i, y + j) == needle.get_pixel(i, j);
            if (!same) continue;
            // Equal-size boxes: IoU = inter / (2*area - inter); suppressed when > 3/10.
            bool suppressed = false;
            for (const auto& k : kept) {
                const long long ix = std::max(0, std::min(k.left + w, x + w) - std::max(k.left, x));
                const long long iy = std::max(0, std::min(k.top + h, y + h) - std::max(k.top, y));
                const long long inter = ix * iy;
                if (inter * 10 > 3 * (2LL * w * h - inter)) suppressed = true;
            }
            if (!suppressed) kept.push_back(Rect{x, y, w, h});
        }
    }
    return kept;
}

struct Outcome {
    enum Kind { found, missing, ambiguous, rejected } kind;
    Rect rect{};
    bool operator==(const Outcome&) const = default;
};

std::string describe(const Outcome& o) {
    static const char* names[] = {"found", "missing", "ambiguous", "rejected"};
    return std::string(names[o.kind]) + "@" + std::to_string(o.rect.left) + "," + std::to_string(o.rect.top);
}

Outcome expected_outcome(const Screenshot& hay, const Screenshot& needle, const Rect& region) {
    if (needle.width() > hay.width() || needle.height() > hay.height()) return {Outcome::rejected};
    const auto hits = oracle_exact(hay, needle);
    if (hits.empty()) return {Outcome::missing};
    if (hits.size() > 1) return {Outcome::ambiguous};
    return {Outcome::found, Rect{hits[0].left + region.left, hits[0].top + region.top, hits[0].width, hits[0].height}};
}

parity::TargetProbe probe_for(const Screenshot& frame, const Rect& region) {
    parity::TargetProbe p;
    p.require_active = [] {};
    p.is_active = [] { return true; };
    p.window_rect = [region] { return region; };
    p.region = [region] { return region; };
    p.capture = [frame](Rect) { return frame; };
    p.now = [] { return std::chrono::steady_clock::time_point{}; };
    p.sleep = [](std::chrono::nanoseconds) {};
    return p;
}

Outcome observe_target(const Screenshot& hay, const Screenshot& needle, std::optional<float> confidence,
                       const Rect& region) {
    try {
        const auto hit = parity::locate_target(probe_for(hay, region), needle, confidence,
                                               std::chrono::seconds{0}, no_check);
        return {Outcome::found, hit.found};
    } catch (const autogui::Error& error) {
        if (error.code() == autogui::ErrorCode::ImageNotFound) return {Outcome::missing};
        if (error.code() == autogui::ErrorCode::InvalidArgument) {
            return {std::string_view(error.what()).find("multiple") != std::string_view::npos
                        ? Outcome::ambiguous : Outcome::rejected};
        }
        throw;
    }
}

std::size_t g_exact_cases = 0;

// Compares the full-set API with the oracle and the early-exit tool path with
// the oracle's classification.
void check_exact_case(const Screenshot& hay, const Screenshot& needle, const std::string& label) {
    constexpr Rect region{-37, 11, 0, 0};
    ++g_exact_cases;
    const auto expected = expected_outcome(hay, needle, region);
    const auto got = observe_target(hay, needle, std::nullopt, region);
    require(got == expected, "exact locate_target " + label + ": expected " + describe(expected) + ", got "
                                 + describe(got));
    if (expected.kind == Outcome::rejected) return;
    const auto full = parity::locate_matches(hay, needle, std::nullopt, no_check);
    require(full == oracle_exact(hay, needle), "locate_matches did not return the full suppressed set: " + label);
}

void exact_locate_matches_full_search() {
    // (a) Every solid strip pair: IoU thresholds at every shift distance,
    // including the exact 0.3 boundary (w=13, shift 7 survives).
    for (unsigned width = 1; width <= 40; ++width)
        for (unsigned needle = 1; needle <= width + 1; ++needle)
            check_exact_case(Screenshot::solid(width, 1, {9, 9, 9}), Screenshot::solid(needle, 1, {9, 9, 9}),
                             "strip " + std::to_string(width) + "/" + std::to_string(needle));
    // (b) Every solid rectangle pair in a small box.
    for (unsigned w = 1; w <= 12; ++w)
        for (unsigned h = 1; h <= 6; ++h)
            for (unsigned nw = 1; nw <= w; ++nw)
                for (unsigned nh = 1; nh <= h; ++nh)
                    check_exact_case(Screenshot::solid(w, h, {4, 5, 6}), Screenshot::solid(nw, nh, {4, 5, 6}),
                                     "solid " + std::to_string(w) + "x" + std::to_string(h) + "/"
                                         + std::to_string(nw) + "x" + std::to_string(nh));
    // (c) Fixed-seed random two/three-colour frames, needle either cut from the
    // frame (at least one match) or random.
    Lcg rng{0x5eed2026ULL};
    const std::array<Rgb, 3> palette{Rgb{1, 2, 3}, Rgb{250, 251, 252}, Rgb{7, 200, 9}};
    constexpr std::array<unsigned, 5> densities{0, 1, 4, 7, 8};
    for (int index = 0; index < 4000; ++index) {
        const unsigned w = 1 + rng.below(10), h = 1 + rng.below(6);
        const unsigned colours = 2 + rng.below(2);
        const auto density = densities[rng.below(5)];
        Screenshot frame = Screenshot::solid(w, h, palette[0]);
        for (unsigned y = 0; y < h; ++y)
            for (unsigned x = 0; x < w; ++x)
                if (rng.below(8) < density) frame.set_pixel(x, y, palette[1 + rng.below(colours - 1)]);
        const unsigned nw = 1 + rng.below(std::min(4U, w + 1)), nh = 1 + rng.below(std::min(3U, h + 1));
        Screenshot needle;
        if (rng.below(2) == 0 && nw <= w && nh <= h) {
            needle = frame.region(Rect{static_cast<int>(rng.below(w - nw + 1)), static_cast<int>(rng.below(h - nh + 1)),
                                       static_cast<int>(nw), static_cast<int>(nh)});
        } else {
            needle = Screenshot::solid(nw, nh, palette[0]);
            for (unsigned y = 0; y < nh; ++y)
                for (unsigned x = 0; x < nw; ++x) needle.set_pixel(x, y, palette[rng.below(colours)]);
        }
        check_exact_case(frame, needle, "random #" + std::to_string(index));
    }
    std::cout << g_exact_cases << " exact locate cases\n";
}

// The confidence path is unchanged by the early exit: it must keep reporting
// every surviving match, so ambiguity is decided on the full set.
void confidence_locate_is_unchanged() {
    Lcg rng{0xc0ffee11ULL};
    std::size_t cases = 0;
    for (int index = 0; index < 240; ++index) {
        const unsigned w = 14 + rng.below(8), h = 9 + rng.below(5);
        Screenshot frame = Screenshot::solid(w, h, {0, 0, 0});
        for (auto& byte : frame.pixels_mut()) byte = static_cast<std::uint8_t>(rng.below(256));
        const unsigned nw = 4 + rng.below(3), nh = 3 + rng.below(3);
        Screenshot needle = Screenshot::solid(nw, nh, {0, 0, 0});
        for (auto& byte : needle.pixels_mut()) byte = static_cast<std::uint8_t>(rng.below(256));
        const unsigned plants = rng.below(4);
        for (unsigned p = 0; p < plants; ++p) {
            const int px = static_cast<int>(rng.below(w - nw + 1)), py = static_cast<int>(rng.below(h - nh + 1));
            for (unsigned y = 0; y < nh; ++y)
                for (unsigned x = 0; x < nw; ++x) frame.set_pixel(px + x, py + y, needle.get_pixel(x, y));
        }
        constexpr Rect region{5, -9, 0, 0};
        const auto all = parity::locate_matches(frame, needle, 0.95F, no_check);
        const auto got = observe_target(frame, needle, 0.95F, region);
        Outcome expected = all.empty() ? Outcome{Outcome::missing}
                           : all.size() > 1 ? Outcome{Outcome::ambiguous}
                                            : Outcome{Outcome::found, Rect{all[0].left + 5, all[0].top - 9, all[0].width, all[0].height}};
        require(got == expected, "confidence locate_target diverged from locate_matches #" + std::to_string(index)
                                     + ": " + describe(expected) + " vs " + describe(got));
        ++cases;
    }
    std::cout << cases << " confidence locate cases\n";
}

// ---------------------------------------------------------------------------
// PR #10: a failed backend release keeps the hold for key_up, release_inputs
// and the stop watcher's release function.

std::string bname(autogui::MouseButton b) { return "button:" + std::string(parity::button_name(b)); }

class RecordingBackend final : public autogui::Backend {
  public:
    RecordingBackend() = default;
    autogui::Point mouse_pos() const override { return {1, 1}; }
    void move_mouse(autogui::Point) override {}
    void button(autogui::MouseButton b, bool down) override {
        const std::string name = bname(b);
        note(name, down);
    }
    void scroll(std::int32_t, std::int32_t) override {}
    void key(std::string_view name, bool down) override { note("key:" + std::string(name), down); }
    void text(std::string_view) override {}
    autogui::Size screen_size() const override { return {64, 48}; }
    Screenshot capture(std::optional<Rect>) const override { return Screenshot::solid(64, 48, {0, 0, 0}); }

    std::set<std::string> failing;       // items whose release throws
    std::vector<std::string> attempts;   // every release attempt, in order
    std::map<std::string, int> released; // successful releases per item

  private:
    void note(const std::string& item, bool down) {
        if (down) return;
        attempts.push_back(item);
        if (failing.count(item)) throw autogui::Error(autogui::ErrorCode::Input, "simulated release failure");
        ++released[item];
    }
};

constexpr std::array<const char*, 3> held_keys_pool{"shift", "a", "ctrl"};
constexpr std::array<autogui::MouseButton, 3> held_buttons_pool{autogui::MouseButton::Left,
                                                                autogui::MouseButton::Right,
                                                                autogui::MouseButton::Middle};

struct Rig {
    std::unique_ptr<autogui::AutoGui> gui;
    RecordingBackend* backend{};
    std::unique_ptr<autogui::stop::StopLatch> stop;
    std::unique_ptr<parity::Session> session;
    std::vector<std::string> keys;    // canonical, press order
    std::vector<std::string> buttons; // press order, "button:<name>"
};

Rig make_rig(const std::vector<std::string>& key_order, const std::vector<autogui::MouseButton>& button_order) {
    Rig rig;
    auto owned = std::make_unique<RecordingBackend>();
    rig.backend = owned.get();
    rig.gui = std::make_unique<autogui::AutoGui>(std::move(owned));
    rig.gui->settings_mut().pause = std::chrono::milliseconds{0};
    rig.stop = std::make_unique<autogui::stop::StopLatch>();
    rig.session = std::make_unique<parity::Session>(*rig.gui, *rig.stop);
    parity::cua_set_release_backend(*rig.session, *rig.backend);
    cua_input::InputOps press;
    press.press_key = [&](const std::string& k) { rig.backend->key(k, true); };
    press.press_button = [&](autogui::MouseButton b) { rig.backend->button(b, true); };
    for (const auto& key : key_order) {
        rig.session->held_inputs().with([&](cua_input::HeldInputs& held) {
            const auto canonical = held.check_hold(key);
            held.press_key(canonical, press);
            rig.keys.push_back(canonical);
        });
    }
    for (const auto button : button_order) {
        rig.session->held_inputs().with([&](cua_input::HeldInputs& held) {
            held.press_button(button, press);
            rig.buttons.push_back(bname(button));
        });
    }
    return rig;
}

std::vector<std::string> ledger_keys(Rig& rig) {
    return rig.session->held_inputs().with([](cua_input::HeldInputs& held) { return held.keys(); });
}
std::vector<std::string> ledger_buttons(Rig& rig) {
    return rig.session->held_inputs().with([](cua_input::HeldInputs& held) {
        std::vector<std::string> out;
        for (const auto& name : held.button_names()) out.push_back("button:" + name);
        return out;
    });
}

bool call_throws_input(Rig& rig, const std::string& tool, const json& args) {
    try {
        (void)rig.session->call(tool, args);
    } catch (const autogui::Error& error) {
        require(error.code() == autogui::ErrorCode::Input, tool + " raised a different error code");
        return true;
    }
    return false;
}

enum class Route { release_inputs, watcher, key_up };

void run_release_case(Route route, unsigned held_mask, unsigned fail_submask, bool reversed) {
    std::vector<std::string> key_order;
    std::vector<autogui::MouseButton> button_order;
    for (unsigned i = 0; i < 3; ++i)
        if (held_mask & (1U << i)) key_order.emplace_back(held_keys_pool[i]);
    for (unsigned i = 0; i < 3; ++i)
        if (held_mask & (1U << (3 + i))) button_order.push_back(held_buttons_pool[i]);
    if (reversed) {
        std::reverse(key_order.begin(), key_order.end());
        std::reverse(button_order.begin(), button_order.end());
    }
    auto rig = make_rig(key_order, button_order);
    const std::string label = "route " + std::to_string(static_cast<int>(route)) + " held=" + std::to_string(held_mask)
                              + " fail=" + std::to_string(fail_submask) + (reversed ? " reversed" : "");
    std::vector<std::string> failing_keys, failing_buttons;
    for (const auto& key : rig.keys)
        for (unsigned i = 0; i < 3; ++i)
            if ((fail_submask & (1U << i)) && key == cua_input::HeldInputs{}.check_hold(held_keys_pool[i]))
                failing_keys.push_back(key);
    for (std::size_t i = 0; i < rig.buttons.size(); ++i) {
        for (unsigned j = 0; j < 3; ++j) {
            if (!(fail_submask & (1U << (3 + j)))) continue;
            if (rig.buttons[i] == bname(held_buttons_pool[j]))
                failing_buttons.push_back(rig.buttons[i]);
        }
    }
    for (const auto& k : failing_keys) rig.backend->failing.insert("key:" + k);
    for (const auto& b : failing_buttons) rig.backend->failing.insert(b);

    // Expected attempt order: buttons in press order, keys in reverse press order.
    std::vector<std::string> expected_attempts = rig.buttons;
    for (auto it = rig.keys.rbegin(); it != rig.keys.rend(); ++it) expected_attempts.push_back("key:" + *it);
    const auto still = [&](const std::vector<std::string>& pressed, const std::vector<std::string>& failing,
                           bool is_key) {
        std::vector<std::string> out;
        for (const auto& item : pressed)
            if (std::find(failing.begin(), failing.end(), item) != failing.end()) out.push_back(item);
        (void)is_key;
        return out;
    };

    if (route == Route::key_up) {
        for (const auto& key : rig.keys) {
            const bool fails = std::find(failing_keys.begin(), failing_keys.end(), key) != failing_keys.end();
            const auto before = ledger_keys(rig);
            const bool threw = call_throws_input(rig, "key_up", {{"key", key}});
            require(threw == fails, label + ": key_up outcome did not follow the backend result");
            const auto after = ledger_keys(rig);
            require((std::find(after.begin(), after.end(), key) != after.end()) == fails,
                    label + ": key_up forgot a hold whose release failed, or kept a released one");
            require(after.size() == before.size() - (fails ? 0 : 1), label + ": key_up changed another hold");
        }
        require(ledger_buttons(rig) == rig.buttons, label + ": key_up touched a button hold");
        rig.backend->failing.clear();
        for (const auto& key : failing_keys) {
            require(!call_throws_input(rig, "key_up", {{"key", key}}), label + ": retry after repair failed");
        }
        require(ledger_keys(rig).empty(), label + ": keys left held after repair");
        for (const auto& key : rig.keys)
            require(rig.backend->released["key:" + key] == 1, label + ": key not released exactly once");
        return;
    }

    const auto release_once = [&]() -> bool {
        if (route == Route::release_inputs) return call_throws_input(rig, "release_inputs", json::object());
        parity::cua_release_held_inputs(*rig.session);
        return !ledger_keys(rig).empty() || !ledger_buttons(rig).empty();
    };
    const bool any_failure = !failing_keys.empty() || !failing_buttons.empty();
    const bool failed = release_once();
    require(failed == any_failure, label + ": first release outcome did not follow the backend results");
    require(rig.backend->attempts == expected_attempts, label + ": release order or coverage changed");
    require(ledger_keys(rig) == still(rig.keys, failing_keys, true)
                && ledger_buttons(rig) == still(rig.buttons, failing_buttons, false),
            label + ": ledger is not exactly the set of failed releases");
    // Unaffected inputs are released once, failed ones not at all yet.
    for (const auto& item : expected_attempts) {
        const bool fails = rig.backend->failing.count(item) != 0;
        require(rig.backend->released[item] == (fails ? 0 : 1), label + ": wrong release count for " + item);
    }
    rig.backend->failing.clear();
    rig.backend->attempts.clear();
    const bool second_failed = release_once();
    require(!second_failed && ledger_keys(rig).empty() && ledger_buttons(rig).empty(),
            label + ": repaired backend could not release the retained holds");
    std::vector<std::string> retry;
    for (const auto& b : rig.buttons)
        if (std::find(failing_buttons.begin(), failing_buttons.end(), b) != failing_buttons.end()) retry.push_back(b);
    for (auto it = rig.keys.rbegin(); it != rig.keys.rend(); ++it)
        if (std::find(failing_keys.begin(), failing_keys.end(), *it) != failing_keys.end()) retry.push_back("key:" + *it);
    require(rig.backend->attempts == retry, label + ": retry attempted something other than the retained holds");
    for (const auto& item : expected_attempts)
        require(rig.backend->released[item] == 1, label + ": item not released exactly once overall: " + item);
    require(!release_once() && rig.backend->attempts == retry, label + ": release is not idempotent");
}

void failed_releases_keep_holds() {
    std::size_t cases = 0;
    for (const Route route : {Route::release_inputs, Route::watcher, Route::key_up}) {
        for (unsigned held = 0; held < (1U << 6); ++held) {
            // every subset of the held items fails
            for (unsigned fail = held;; fail = (fail - 1) & held) {
                // Press order is reversed on a deterministic half of the cases.
                run_release_case(route, held, fail, ((held ^ fail) & 1U) != 0);
                ++cases;
                if (fail == 0) break;
            }
        }
    }
    std::cout << cases << " failed-release cases\n";
}

// ---------------------------------------------------------------------------
// PR #10: the shared strict argument visitor. Keys are visited in sorted
// order, each value is validated as it is seen, and only afterwards is a
// missing or out-of-range field reported.

struct Expectation {
    std::string needle; // substring the message must carry
    std::string label;
};

std::string message_of(parity::Session& session, const std::string& tool, const json& args) {
    try {
        (void)session.call(tool, args);
    } catch (const std::exception& error) {
        return error.what();
    }
    throw std::runtime_error(tool + " accepted arguments that the oracle says are invalid: " + args.dump());
}

void check_message(parity::Session& session, const std::string& tool, const json& args, const std::string& needle) {
    const auto text = message_of(session, tool, args);
    require(text.find(needle) != std::string::npos, tool + " " + args.dump() + ": expected `" + needle + "` in `"
                                                        + text + "`");
}

void visitor_precedence() {
    auto fake = std::make_unique<autogui::FakeBackend>(64, 48);
    autogui::AutoGui gui(std::move(fake));
    autogui::stop::StopLatch stop;
    parity::Session session(gui, stop);
    std::size_t cases = 0;

    // screensaver: fields action (string), seconds (u64 or null). Only inputs
    // that fail before any platform access are executed.
    for (const auto& action : std::vector<std::optional<json>>{std::nullopt, json("status"), json(7)})
        for (const auto& seconds : std::vector<std::optional<json>>{std::nullopt, json(nullptr), json(5), json("x"), json(-1)})
            for (const bool aaa : {false, true})
                for (const bool zzz : {false, true}) {
                    json args = json::object();
                    if (action) args["action"] = *action;
                    if (seconds) args["seconds"] = *seconds;
                    if (aaa) args["aaa"] = 1;
                    if (zzz) args["zzz"] = 1;
                    std::string needle;
                    if (aaa) needle = "unknown field `aaa`";
                    else if (action && !action->is_string()) needle = "expected a string";
                    else if (seconds && (seconds->is_string() || seconds->is_number_integer() && *seconds < 0))
                        needle = "expected u64";
                    else if (zzz) needle = "unknown field `zzz`";
                    else if (!action) needle = "missing field `action`";
                    else continue; // would reach the platform
                    check_message(session, "screensaver", args, needle);
                    ++cases;
                }
    for (const auto& scalar : {json(nullptr), json(5), json("x"), json::array()}) {
        check_message(session, "screensaver", scalar, "expected struct Saver");
        ++cases;
    }

    // run: fields steps, settle_ms, image; every case fails during parsing.
    const std::vector<std::optional<json>> steps_domain{
        std::nullopt, json::array(), json("x"), json::parse(R"([{"tool":"nope"}])"),
        json::parse(R"([{"tool":"nope","bogus":1}])"), json::parse(R"([{"arguments":{}}])"),
        json::parse(R"([{"tool":7}])")};
    for (const bool aaa : {false, true})
        for (const auto& image : std::vector<std::optional<json>>{std::nullopt, json(7), json("last"), json("bad")})
            for (const auto& settle : std::vector<std::optional<json>>{std::nullopt, json(nullptr), json("x"), json(3000), json(5)})
                for (const auto& steps : steps_domain) {
                    json args = json::object();
                    if (aaa) args["aaa"] = 1;
                    if (image) args["image"] = *image;
                    if (settle) args["settle_ms"] = *settle;
                    if (steps) args["steps"] = *steps;
                    // Visit order: aaa, image, settle_ms, steps.
                    std::string needle;
                    if (aaa) needle = "unknown field `aaa`";
                    else if (image && image->is_number()) needle = "expected a string";
                    else if (settle && settle->is_string()) needle = "expected u64";
                    else if (steps && steps->is_string()) needle = "expected a sequence";
                    else if (steps && steps->is_array() && !steps->empty() && (*steps)[0].contains("bogus"))
                        needle = "unknown field `bogus`";
                    else if (steps && steps->is_array() && !steps->empty() && !(*steps)[0].contains("tool"))
                        needle = "missing field `tool`";
                    else if (steps && steps->is_array() && !steps->empty() && (*steps)[0]["tool"].is_number())
                        needle = "expected a string";
                    else if (!steps) needle = "missing field `steps`";
                    else if (steps->empty()) needle = "steps must contain 1..8";
                    else if (settle && settle->is_number() && *settle > 2000) needle = "settle_ms must be 0..2000";
                    else if (image && *image == "bad") needle = "image must be none or last";
                    else needle = "unknown tool in steps";
                    check_message(session, "run", args, needle);
                    ++cases;
                }

    // wait_change: keys sorted display, region, settle_ms, target, threshold,
    // timeout, tolerance. Neither target nor display is ever given, so the
    // desktop is never read.
    const std::vector<std::optional<json>> region_domain{
        std::nullopt, json("x"), json::parse(R"({"x":1,"y":1,"width":1,"height":1,"zz":2})"),
        json::parse(R"({"x":"a"})"), json::parse(R"({"x":1,"y":1,"width":1,"height":1})")};
    for (const bool aaa : {false, true})
        for (const auto& region : region_domain)
            for (const auto& threshold : std::vector<std::optional<json>>{std::nullopt, json("x"), json(0.5)})
                for (const auto& tolerance : std::vector<std::optional<json>>{std::nullopt, json(-1)}) {
                    json args = json::object();
                    if (aaa) args["aaa"] = 1;
                    if (region) args["region"] = *region;
                    if (threshold) args["threshold"] = *threshold;
                    if (tolerance) args["tolerance"] = *tolerance;
                    std::string needle;
                    if (aaa) needle = "unknown field `aaa`";
                    else if (region && region->is_string()) needle = "expected struct Region";
                    else if (region && region->contains("zz")) needle = "unknown field `zz`";
                    else if (region && region->contains("x") && (*region)["x"].is_string()) needle = "expected i32";
                    else if (threshold && threshold->is_string()) needle = "expected f64";
                    else if (tolerance) needle = "expected u32";
                    else needle = "supply exactly one of target or display";
                    check_message(session, "wait_change", args, needle);
                    ++cases;
                }
    std::cout << cases << " argument-precedence cases\n";
}

// ---------------------------------------------------------------------------
// PR #10: one WIC encoder serves both capture routes. Every image must round
// trip losslessly through each route, and the routes must agree.

std::vector<std::uint8_t> base64_decode(const std::string& text) {
    std::vector<std::uint8_t> out;
    std::uint32_t accumulator = 0;
    int bits = 0;
    for (const char c : text) {
        int value;
        if (c >= 'A' && c <= 'Z') value = c - 'A';
        else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
        else if (c >= '0' && c <= '9') value = c - '0' + 52;
        else if (c == '+') value = 62;
        else if (c == '/') value = 63;
        else if (c == '=') break;
        else throw std::runtime_error("base64 contains a character outside the alphabet");
        accumulator = (accumulator << 6) | static_cast<std::uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((accumulator >> bits) & 0xFF));
        }
    }
    return out;
}

Screenshot decode(const std::string& base64) {
    const auto bytes = base64_decode(base64);
    require(bytes.size() > 8 && bytes[0] == 137 && bytes[1] == 'P', "encoder output is not a PNG");
    return parity::decode_image_bytes(bytes);
}

void shared_encoder_round_trips() {
    std::size_t cases = 0;
    Lcg rng{0xbadc0de5ULL};
    constexpr std::array<std::pair<unsigned, unsigned>, 14> sizes{{{1, 1}, {1, 7}, {7, 1}, {2, 2}, {3, 5}, {13, 5},
                                                                   {16, 16}, {17, 3}, {64, 3}, {100, 1}, {255, 2},
                                                                   {256, 1}, {257, 3}, {300, 40}}};
    for (const auto& [w, h] : sizes) {
        for (int pattern = 0; pattern < 5; ++pattern) {
            Screenshot image = Screenshot::solid(w, h, {0, 0, 0});
            for (std::size_t i = 0; i < image.pixels().size(); ++i) {
                auto& byte = image.pixels_mut()[i];
                switch (pattern) {
                case 0: byte = static_cast<std::uint8_t>(rng.below(256)); break;
                case 1: byte = static_cast<std::uint8_t>((i * 7) & 0xFF); break;
                case 2: byte = i % 3 == 0 ? 255 : 0; break;      // distinct channel order
                case 3: byte = i % 3 == 2 ? 255 : 0; break;
                default: byte = static_cast<std::uint8_t>(i % 2 ? 0 : 255); break;
                }
            }
            const std::string label = std::to_string(w) + "x" + std::to_string(h) + " pattern " + std::to_string(pattern);
            const auto legacy = cppautogui::native::encode_capture_png(image, {0, 0});
            const auto agent = parity::encode_png(image, std::nullopt);
            require(decode(legacy.png_base64) == image, "legacy route did not round trip " + label);
            require(decode(agent.png_base64) == image, "parity route did not round trip " + label);
            require(legacy.png_base64 == agent.png_base64, "the two routes disagree on unscaled output " + label);
            ++cases;
            if (w >= 257) {
                for (const unsigned max_width : {256U, 257U}) {
                    const auto expected = parity::agent_image_size(w, h, max_width);
                    const auto scaled = parity::encode_png(image, max_width);
                    const auto decoded = decode(scaled.png_base64);
                    require(scaled.image.width == expected.width && scaled.image.height == expected.height
                                && static_cast<int>(decoded.width()) == expected.width
                                && static_cast<int>(decoded.height()) == expected.height,
                            "parity downscale geometry is inconsistent " + label);
                    const auto legacy_scaled = cppautogui::native::encode_capture_png(image, {0, 0}, max_width);
                    require(legacy_scaled.geometry.image.width == expected.width
                                && legacy_scaled.geometry.image.height == expected.height
                                && decode(legacy_scaled.png_base64) == decoded,
                            "scaled output differs between the routes " + label);
                    ++cases;
                }
            }
        }
    }
    std::cout << cases << " encoder cases\n";
}

} // namespace

int main() {
    for (const auto& [name, test] : std::array<std::pair<const char*, void (*)()>, 5>{{
             {"exact locate early exit equals full search", exact_locate_matches_full_search},
             {"confidence locate keeps the full set", confidence_locate_is_unchanged},
             {"failed releases keep holds (release_inputs, watcher, key_up)", failed_releases_keep_holds},
             {"strict argument visitor precedence", visitor_precedence},
             {"shared PNG encoder round trips", shared_encoder_round_trips},
         }}) {
        try {
            const auto began = std::chrono::steady_clock::now();
            test();
            std::cout << "PASS " << name << " (" << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count() << " ms)\n";
        } catch (const std::exception& error) {
            std::cerr << "FAIL " << name << ": " << error.what() << '\n';
            return 1;
        }
    }
}
