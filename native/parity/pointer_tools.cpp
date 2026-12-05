#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pointer_tools.hpp"

#include "capture_tools.hpp"
#include "errors.hpp"

#include <autogui/dpi.hpp>
#include <autogui/error.hpp>
#include <autogui/failsafe.hpp>
#include <autogui/tween.hpp>

#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>

namespace cppautogui::native::parity {
namespace {

using autogui::Error;
using autogui::ErrorCode;
using autogui::MouseButton;
using autogui::Point;
using autogui::Rect;
using nlohmann::json;
using std::chrono::milliseconds;
using std::chrono::nanoseconds;

constexpr nanoseconds sleep_slice = milliseconds{16};

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

struct HandleCloser {
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};
using Handle = std::unique_ptr<std::remove_pointer_t<HANDLE>, HandleCloser>;

// Sleeps with a high-resolution waitable timer, as Rust's thread::sleep does
// on Windows 10 1803+; std::this_thread::sleep_for (Sleep) rounds up to the
// 15.6 ms system tick, which would double the 16 ms poll interval.
void precise_sleep(nanoseconds duration) {
    if (duration <= nanoseconds{0}) {
        return;
    }
    const Handle timer{CreateWaitableTimerExW(nullptr, nullptr,
                                              CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                              TIMER_ALL_ACCESS)};
    if (timer) {
        LARGE_INTEGER due{};
        due.QuadPart = -std::max<long long>(duration.count() / 100, 1); // relative, 100 ns units
        if (SetWaitableTimer(timer.get(), &due, 0, nullptr, nullptr, FALSE) &&
            WaitForSingleObject(timer.get(), INFINITE) == WAIT_OBJECT_0) {
            return;
        }
    }
    std::this_thread::sleep_for(duration);
}

milliseconds to_ms(nanoseconds d) {
    return std::chrono::duration_cast<milliseconds>(d + nanoseconds{500'000});
}

void sleep_pause(const autogui::AutoGui& gui) {
    if (gui.settings().pause.count() > 0) {
        std::this_thread::sleep_for(gui.settings().pause);
    }
}

// AutoGui::check_safety (stop chord, corner fail-safe) in physical pixels.
void safety(autogui::AutoGui& gui) {
    const autogui::DpiGuard dpi;
    gui.check_safety();
}

Point position(autogui::AutoGui& gui) {
    const autogui::DpiGuard dpi;
    return gui.position();
}

// Zeroes the per-call pause for the lifetime of a stroke and restores it on
// every exit path (rsautogui drag_path_display's std::mem::take).
class PauseOverride {
  public:
    explicit PauseOverride(autogui::AutoGui& gui) : gui_(gui), saved_(gui.settings().pause) {
        gui_.settings_mut().pause = milliseconds{0};
    }
    ~PauseOverride() { gui_.settings_mut().pause = saved_; }
    PauseOverride(const PauseOverride&) = delete;
    PauseOverride& operator=(const PauseOverride&) = delete;

  private:
    autogui::AutoGui& gui_;
    milliseconds saved_;
};

// Holds `button` around `body` and releases it on every path; the body's
// error wins over a release error (Rust: `moved?; released?;`).
template <class Body> void hold_button(autogui::AutoGui& gui, MouseButton button, Body&& body) {
    gui.mouse_down(button);
    std::exception_ptr moved;
    try {
        body();
    } catch (...) {
        moved = std::current_exception();
    }
    std::exception_ptr released;
    try {
        gui.mouse_up(button);
    } catch (...) {
        released = std::current_exception();
    }
    if (moved) {
        std::rethrow_exception(moved);
    }
    if (released) {
        std::rethrow_exception(released);
    }
}

enum class Action { Click, Scroll, Move, Drag, Path };

struct PointerCall {
    std::optional<std::string> target;
    std::optional<std::string> display;
    std::string capture_id;
    std::int32_t x{0};
    std::int32_t y{0};
    Action action{Action::Click};
    MouseButton button{MouseButton::Left};
    std::uint32_t clicks{1};
    std::int32_t scroll_clicks{0};
    bool horizontal{false};
    nanoseconds duration{0};
    std::optional<std::pair<std::int32_t, std::int32_t>> to{}; // drag destination (image)
    std::vector<Point> path{};                                  // image points, then desktop
};

PointerCall pointer_call(const std::string& name, const json& args) {
    PointerCall c;
    if (name == "scroll") {
        const Args a(args, {"target", "display", "capture_id", "x", "y", "clicks", "horizontal"},
                     "struct Scroll");
        c.target = a.opt_string("target");
        c.display = a.opt_string("display");
        c.capture_id = a.string("capture_id");
        c.x = a.i32("x");
        c.y = a.i32("y");
        const auto clicks = a.i32("clicks");
        c.horizontal = a.opt_bool("horizontal").value_or(false);
        if (clicks == 0 || clicks < -100 || clicks > 100) {
            throw Error(ErrorCode::InvalidArgument, "scroll clicks must be -100..100 and nonzero");
        }
        c.action = Action::Scroll;
        c.scroll_clicks = clicks;
        return c;
    }
    if (name == "pointer_move") {
        const Args a(args, {"target", "display", "capture_id", "x", "y"}, "struct PointerMove");
        c.target = a.opt_string("target");
        c.display = a.opt_string("display");
        c.capture_id = a.string("capture_id");
        c.x = a.i32("x");
        c.y = a.i32("y");
        c.action = Action::Move;
        return c;
    }
    if (name == "drag") {
        const Args a(args,
                     {"target", "display", "capture_id", "x", "y", "to_x", "to_y", "button",
                      "duration_ms"},
                     "struct Drag");
        c.target = a.opt_string("target");
        c.display = a.opt_string("display");
        c.capture_id = a.string("capture_id");
        c.x = a.i32("x");
        c.y = a.i32("y");
        const auto to_x = a.i32("to_x");
        const auto to_y = a.i32("to_y");
        const auto button = a.opt_string("button");
        const auto duration = a.opt_u64("duration_ms").value_or(300);
        if (duration > 5000) {
            throw Error(ErrorCode::InvalidArgument, "duration_ms must be 0..5000");
        }
        c.action = Action::Drag;
        c.button = parse_button(button);
        c.duration = milliseconds{duration};
        c.to = std::pair{to_x, to_y};
        return c;
    }
    if (name == "drag_path") {
        const Args a(args, {"target", "display", "capture_id", "points", "button", "duration_ms"},
                     "struct DragPath");
        c.target = a.opt_string("target");
        c.display = a.opt_string("display");
        c.capture_id = a.string("capture_id");
        for (const auto& p : to_sequence(a.required("points"))) {
            const Args point(p, {"x", "y"}, "struct PathPoint");
            c.path.push_back(Point{point.i32("x"), point.i32("y")});
        }
        const auto button = a.opt_string("button");
        const auto duration = a.opt_u64("duration_ms").value_or(600);
        if (c.path.size() < 2 || c.path.size() > 256) {
            throw Error(ErrorCode::InvalidArgument, "points must contain 2..256 entries");
        }
        if (duration > 10000) {
            throw Error(ErrorCode::InvalidArgument, "duration_ms must be 0..10000");
        }
        c.action = Action::Path;
        c.button = parse_button(button);
        c.duration = milliseconds{duration};
        c.x = c.path.front().x;
        c.y = c.path.front().y;
        return c;
    }
    const Args a(args, {"target", "display", "capture_id", "x", "y", "button", "clicks"},
                 "struct CapturedPoint");
    c.target = a.opt_string("target");
    c.display = a.opt_string("display");
    c.capture_id = a.string("capture_id");
    c.x = a.i32("x");
    c.y = a.i32("y");
    const auto button = a.opt_string("button");
    const auto clicks = a.opt_u32("clicks").value_or(1);
    if (clicks < 1 || clicks > 3) {
        throw Error(ErrorCode::InvalidArgument, "clicks must be 1..3");
    }
    c.action = Action::Click;
    c.button = parse_button(button);
    c.clicks = clicks;
    return c;
}

// Moves a held button from `from` to `to`: one linear tween on the primary
// monitor, three validated steps on an explicit display.
void drag_move(autogui::AutoGui& gui, const Display* display, Point from, Point to,
               nanoseconds duration, const Check& check) {
    check();
    if (!display) {
        const autogui::DpiGuard dpi;
        gui.move_to(to.x, to.y, to_ms(duration), autogui::tweens::linear);
    } else {
        for (const auto point : drag_path(from, to, 3)) {
            // The button is held: keep cancellation and the fail-safe live.
            sleep_sliced(duration / 3, [&] {
                check();
                failsafe(gui);
            });
            move_to_display(gui, *display, point, check);
        }
    }
    check();
}

// Moves a held button through points[1..] on an explicit display, one
// validated point per segment, with durations split by segment length.
void drag_path_display(autogui::AutoGui& gui, const Display& display,
                       const std::vector<Point>& points, nanoseconds duration,
                       const Check& check) {
    check();
    const auto durations = path_durations(points, duration);
    {
        // Per-move pauses would stretch a 256-point path by seconds.
        const PauseOverride no_pause(gui);
        for (std::size_t i = 1; i < points.size(); ++i) {
            sleep_sliced(durations[i - 1], [&] {
                check();
                failsafe(gui);
            });
            move_to_display(gui, display, points[i], check);
        }
    }
    check();
}

json optional_json(const std::optional<std::string>& value) {
    return value ? json(*value) : json(nullptr);
}

} // namespace

std::int32_t scale_axis(std::int32_t v, std::int32_t image, std::int32_t desktop) noexcept {
    if (image == desktop || image <= 0) {
        return v;
    }
    const auto mapped = (2 * static_cast<std::int64_t>(v) + 1) * desktop / (2 * static_cast<std::int64_t>(image));
    if (mapped > std::numeric_limits<std::int32_t>::max() ||
        mapped < std::numeric_limits<std::int32_t>::min()) {
        return std::numeric_limits<std::int32_t>::max();
    }
    return static_cast<std::int32_t>(mapped);
}

Patch proof_patch(const CaptureProof& proof, Point point) {
    const auto x = static_cast<std::int64_t>(point.x) - proof.region.left;
    const auto y = static_cast<std::int64_t>(point.y) - proof.region.top;
    const auto left = std::max<std::int64_t>(x - 16, 0);
    const auto top = std::max<std::int64_t>(y - 16, 0);
    const auto right = std::min<std::int64_t>(x + 16, proof.region.width);
    const auto bottom = std::min<std::int64_t>(y + 16, proof.region.height);
    const Rect local{static_cast<std::int32_t>(left), static_cast<std::int32_t>(top),
                     static_cast<std::int32_t>(right - left),
                     static_cast<std::int32_t>(bottom - top)};
    auto pixels = crop(proof.frame, local);
    return Patch{Rect{proof.region.left + local.left, proof.region.top + local.top, local.width,
                      local.height},
                 std::move(pixels)};
}

void proof_verify(const CaptureProof& proof, Session& session, const autogui::Window* window,
                  const Display* display, Point point, const Check& check) {
    auto& gui = session.gui();
    check();
    proof.fresh(session.now());
    if (display) {
        display->validate();
    }
    // Display-level proofs have no window; focus and geometry checks apply
    // only to window proofs. Freshness, display and pixels apply to both.
    if (window) {
        active(*window);
        if (window->box_rect() != proof.bounds ||
            screen_region(gui, *window, display) != proof.region) {
            throw Error(ErrorCode::InvalidArgument, "window/display geometry changed; capture again");
        }
    }
    const auto patch = proof_patch(proof, point);
    if (capture_region(gui, display, patch.region) != patch.pixels) {
        throw Error(ErrorCode::InvalidArgument,
                    "pixels or hover changed; cursor may be positioned; capture again before "
                    "retrying");
    }
    check();
    proof.fresh(session.now());
    if (window) {
        active(*window);
        if (window->box_rect() != proof.bounds) {
            throw Error(ErrorCode::InvalidArgument, "window moved before input; capture again");
        }
    }
    if (display) {
        display->validate();
    }
}

MouseButton parse_button(const std::optional<std::string>& name) {
    const std::string_view value = name ? std::string_view(*name) : std::string_view("left");
    if (value == "left") {
        return MouseButton::Left;
    }
    if (value == "right") {
        return MouseButton::Right;
    }
    if (value == "middle") {
        return MouseButton::Middle;
    }
    throw Error(ErrorCode::InvalidArgument, "button must be left, right or middle");
}

std::string_view button_name(MouseButton button) noexcept {
    switch (button) {
    case MouseButton::Right:
        return "right";
    case MouseButton::Middle:
        return "middle";
    case MouseButton::Left:
        break;
    }
    return "left";
}

std::vector<Point> drag_path(Point from, Point to, std::int32_t steps) {
    steps = std::max(steps, 1);
    std::vector<Point> points;
    points.reserve(static_cast<std::size_t>(steps));
    const auto lerp = [steps](std::int32_t a, std::int32_t b, std::int32_t i) {
        return static_cast<std::int32_t>(static_cast<std::int64_t>(a) +
                                         (static_cast<std::int64_t>(b) - a) * i / steps);
    };
    for (std::int32_t i = 1; i <= steps; ++i) {
        points.push_back(Point{lerp(from.x, to.x, i), lerp(from.y, to.y, i)});
    }
    return points;
}

std::vector<nanoseconds> path_durations(const std::vector<Point>& points, nanoseconds total) {
    std::vector<double> lengths;
    for (std::size_t i = 1; i < points.size(); ++i) {
        const double dx = static_cast<double>(points[i].x) - points[i - 1].x;
        const double dy = static_cast<double>(points[i].y) - points[i - 1].y;
        lengths.push_back(std::hypot(dx, dy));
    }
    double sum = 0.0;
    for (const double length : lengths) {
        sum += length;
    }
    const auto ns = static_cast<double>(total.count());
    std::vector<nanoseconds> parts;
    if (sum <= 0.0) {
        const auto count = static_cast<double>(std::max<std::size_t>(lengths.size(), 1));
        parts.assign(lengths.size(), nanoseconds{std::llround(ns / count)});
        return parts;
    }
    for (const double length : lengths) {
        parts.push_back(nanoseconds{std::llround(ns * length / sum)});
    }
    return parts;
}

void sleep_sliced(nanoseconds duration, const std::function<void()>& poll) {
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        poll();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        if (elapsed >= duration) {
            return;
        }
        precise_sleep(std::min<nanoseconds>(duration - elapsed, sleep_slice));
    }
}

void type_chunks(std::string_view text, const std::function<void(std::string_view)>& send) {
    while (!text.empty()) {
        std::size_t end = 0;
        int count = 0;
        // Advance over 32 code points (UTF-8 lead bytes).
        while (end < text.size()) {
            if ((static_cast<unsigned char>(text[end]) & 0xC0) != 0x80) {
                if (count == 32) {
                    break;
                }
                ++count;
            }
            ++end;
        }
        send(text.substr(0, end));
        text.remove_prefix(end);
    }
}

void failsafe(autogui::AutoGui& gui) {
    const auto& settings = gui.settings();
    if (!settings.failsafe) {
        return;
    }
    autogui::failsafe::check(settings, position(gui));
}

void move_to_display(autogui::AutoGui& gui, const Display& display, Point point,
                     const Check& check) {
    const auto poll = [&] {
        if (check) {
            check();
        }
        safety(gui);
    };
    poll();
    display.validate();
    if (!display.contains(point)) {
        throw Error(ErrorCode::InvalidArgument, "point is outside the selected display");
    }
    poll();
    move_cursor_desktop(point);
    const auto start = std::chrono::steady_clock::now();
    while (position(gui) != point) {
        poll();
        if (std::chrono::steady_clock::now() - start >= milliseconds{100}) {
            throw Error(ErrorCode::Input,
                        "cursor did not reach selected display point; no click sent");
        }
        std::this_thread::sleep_for(milliseconds{2});
    }
    display.validate();
    poll();
    sleep_pause(gui);
    poll();
    if (position(gui) != point) {
        throw Error(ErrorCode::Input, "cursor moved during the configured pause; no click sent");
    }
}

void gui_drag_path(autogui::AutoGui& gui, const std::vector<Point>& points, nanoseconds duration,
                   MouseButton button, const Check& check) {
    if (points.size() < 2 || points.size() > 256) {
        throw Error(ErrorCode::InvalidArgument, "drag_path needs 2..=256 points");
    }
    const auto durations = path_durations(points, duration);
    const autogui::DpiGuard dpi;
    const auto poll = [&] {
        if (check) {
            check();
        }
        gui.check_safety();
    };
    {
        // The segment durations pace the stroke; the library pause applies
        // once at the end, as AutoGui::drag_path's after_write.
        const PauseOverride no_pause(gui);
        poll();
        gui.move_to(points.front().x, points.front().y);
        poll();
        hold_button(gui, button, [&] {
            for (std::size_t i = 1; i < points.size(); ++i) {
                poll();
                gui.move_to(points[i].x, points[i].y, to_ms(durations[i - 1]),
                            autogui::tweens::linear);
            }
        });
    }
    poll();
    sleep_pause(gui);
}

ToolResult call_pointer(Session& session, const std::string& name, const json& args,
                        const Check& check) {
    if (!session.capture) {
        throw Error(ErrorCode::InvalidArgument,
                    "no unused capture; call capture or display_capture first");
    }
    const CaptureProof proof = std::move(*session.capture);
    session.capture.reset();
    auto a = pointer_call(name, args);
    const auto now = session.now();
    const auto point = proof.point(a.target, a.display, a.capture_id, a.x, a.y, now);
    std::optional<Point> to;
    if (a.action == Action::Drag && a.to) {
        to = proof.point(a.target, a.display, a.capture_id, a.to->first, a.to->second, now);
    }
    if (a.action == Action::Path) {
        for (auto& p : a.path) {
            p = proof.point(a.target, a.display, a.capture_id, p.x, p.y, now);
        }
    }
    std::optional<autogui::Window> window;
    if (proof.target) {
        window = session.target(*proof.target);
    }
    std::optional<Display> display;
    if (proof.display) {
        display = session.display(*proof.display);
    }
    const autogui::Window* w = window ? &*window : nullptr;
    const Display* d = display ? &*display : nullptr;
    auto& gui = session.gui();
    proof_verify(proof, session, w, d, point, check);
    if (to) {
        proof_verify(proof, session, w, d, *to, check);
    }
    if (a.action == Action::Path) {
        proof_verify(proof, session, w, d, a.path.back(), check);
    }
    if (d) {
        move_to_display(gui, *d, point, check);
    } else {
        const autogui::DpiGuard dpi;
        gui.move_to(point.x, point.y);
    }
    proof_verify(proof, session, w, d, point, check);
    if (position(gui) != point) {
        throw Error(ErrorCode::InvalidArgument, "cursor moved before input; capture again");
    }
    json detail = {
        {"target", optional_json(a.target)},
        {"display", optional_json(a.display)},
        {"capture_id", a.capture_id},
        {"x", point.x},
        {"y", point.y},
        {"note", "input sent; capture again to verify and obtain a new single-use proof"},
    };
    switch (a.action) {
    case Action::Scroll: {
        check();
        const autogui::DpiGuard dpi;
        if (a.horizontal) {
            gui.scroll(0, a.scroll_clicks);
        } else {
            gui.scroll(a.scroll_clicks, 0);
        }
        detail["scroll_clicks"] = a.scroll_clicks;
        detail["horizontal"] = a.horizontal;
        break;
    }
    case Action::Click: {
        check();
        const autogui::DpiGuard dpi;
        gui.click(a.button, a.clicks, milliseconds{50});
        detail["clicked"] = true;
        detail["button"] = button_name(a.button);
        detail["clicks"] = a.clicks;
        break;
    }
    case Action::Move:
        detail["moved"] = true;
        detail["note"] = "cursor moved; no button or wheel input sent";
        break;
    case Action::Drag: {
        check();
        if (w) {
            active(*w);
        }
        const auto end = to.value_or(point);
        hold_button(gui, a.button, [&] { drag_move(gui, d, point, end, a.duration, check); });
        detail["dragged"] = true;
        detail["to"] = {{"x", end.x}, {"y", end.y}};
        detail["button"] = button_name(a.button);
        break;
    }
    case Action::Path: {
        check();
        if (w) {
            active(*w);
        }
        if (!d) {
            // The helper holds the button, releases it on every path and
            // keeps the fail-safe on each segment.
            gui_drag_path(gui, a.path, a.duration, a.button, check);
        } else {
            hold_button(gui, a.button,
                        [&] { drag_path_display(gui, *d, a.path, a.duration, check); });
        }
        const auto end = a.path.empty() ? point : a.path.back();
        detail["dragged"] = true;
        detail["points_sent"] = a.path.size();
        detail["to"] = {{"x", end.x}, {"y", end.y}};
        detail["button"] = button_name(a.button);
        break;
    }
    }
    return ToolResult{std::move(detail)};
}

} // namespace cppautogui::native::parity
