// Port of rsautogui crates/control/src/mcp/change.rs (commit 3e52013).
#include "change_tools.hpp"

#include "args_decode.hpp"
#include "capture_tools.hpp"
#include "errors.hpp"

#include <autogui/diff.hpp>
#include <autogui/error.hpp>
#include <autogui/window.hpp>

#include <algorithm>
#include <initializer_list>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

namespace cppautogui::native::parity {
namespace {

using autogui::Error;
using autogui::ErrorCode;
using autogui::Rect;
using nlohmann::json;
using namespace std::chrono_literals;

constexpr auto sleep_slice = 16ms;

// serde's derived visitor for a `deny_unknown_fields` struct: keys in
// sorted order (serde_json's Map is a BTreeMap, like nlohmann's object),
// the first unknown key fails with serde's wording (raised by Args).
template <class F>
void visit_struct(const json& value, std::initializer_list<std::string_view> fields,
                  std::string_view type, F&& on_field) {
    if (!value.is_object()) {
        [[maybe_unused]] const Args reject(value, fields, type);
    }
    for (const auto& [key, field] : value.items()) {
        if (std::find(fields.begin(), fields.end(), key) == fields.end()) {
            [[maybe_unused]] const Args reject(value, fields, type);
        }
        on_field(key, field);
    }
}

double to_f64(const json& value) {
    if (!value.is_number()) {
        invalid_arguments("invalid type: " + args::describe(value) + ", expected f64");
    }
    return value.get<double>();
}

Rect decode_region(const json& value) {
    std::optional<std::int32_t> x;
    std::optional<std::int32_t> y;
    std::optional<std::int32_t> width;
    std::optional<std::int32_t> height;
    visit_struct(value, {"x", "y", "width", "height"}, "struct Region",
                 [&](const std::string& key, const json& v) {
                     const auto n = to_i32(v);
                     if (key == "x") {
                         x = n;
                     } else if (key == "y") {
                         y = n;
                     } else if (key == "width") {
                         width = n;
                     } else {
                         height = n;
                     }
                 });
    // serde reports the first missing field in declaration order.
    if (!x) {
        invalid_arguments("missing field `x`");
    }
    if (!y) {
        invalid_arguments("missing field `y`");
    }
    if (!width) {
        invalid_arguments("missing field `width`");
    }
    if (!height) {
        invalid_arguments("missing field `height`");
    }
    return Rect{*x, *y, *width, *height};
}

Check or_noop(const Check& check) { return check ? check : Check([] {}); }

// change.rs Source.
using Source = std::variant<autogui::Window, Display>;

} // namespace

Timing Timing::real() {
    return Timing{
        [] { return std::chrono::steady_clock::now(); },
        [](std::chrono::nanoseconds d) { std::this_thread::sleep_for(d); },
    };
}

void paced_sleep(std::chrono::nanoseconds duration, const Check& poll, const Timing& timing) {
    const auto start = timing.now();
    for (;;) {
        if (poll) {
            poll();
        }
        const auto elapsed = timing.now() - start;
        if (elapsed >= duration) {
            return;
        }
        timing.sleep(std::min<std::chrono::nanoseconds>(duration - elapsed, sleep_slice));
    }
}

ChangeRequest parse_change(const json& args) {
    ChangeRequest request;
    std::optional<double> threshold;
    std::optional<std::uint32_t> tolerance;
    std::optional<double> timeout;
    std::optional<std::uint64_t> settle;
    visit_struct(args,
                 {"target", "display", "region", "threshold", "tolerance", "timeout", "settle_ms"},
                 "struct Args", [&](const std::string& key, const json& v) {
                     if (v.is_null()) {
                         return; // every field is an Option
                     }
                     if (key == "target") {
                         request.target = to_string(v);
                     } else if (key == "display") {
                         request.display = to_string(v);
                     } else if (key == "region") {
                         request.region = decode_region(v);
                     } else if (key == "threshold") {
                         threshold = to_f64(v);
                     } else if (key == "tolerance") {
                         tolerance = to_u32(v);
                     } else if (key == "timeout") {
                         timeout = to_f64(v);
                     } else {
                         settle = to_u64(v);
                     }
                 });
    if (request.target.has_value() == request.display.has_value()) {
        throw Error(ErrorCode::InvalidArgument, "supply exactly one of target or display");
    }
    const double t = threshold.value_or(0.01);
    if (!(t >= 0.0 && t <= 1.0)) {
        throw Error(ErrorCode::InvalidArgument, "threshold must be 0..1");
    }
    const auto tol = tolerance.value_or(8);
    if (tol > 255) {
        throw Error(ErrorCode::InvalidArgument, "tolerance must be 0..255");
    }
    const double seconds = timeout.value_or(5.0);
    if (!(seconds >= 0.0 && seconds <= 30.0)) {
        throw Error(ErrorCode::InvalidArgument, "timeout must be 0..30 seconds");
    }
    const auto settle_ms = settle.value_or(0);
    if (settle_ms > 2000) {
        throw Error(ErrorCode::InvalidArgument, "settle_ms must be 0..2000");
    }
    if (request.region && (request.region->width <= 0 || request.region->height <= 0)) {
        throw Error(ErrorCode::InvalidArgument, "region must have positive size");
    }
    request.poll.threshold = t;
    request.poll.tolerance = static_cast<std::uint8_t>(tol);
    request.poll.timeout = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(seconds));
    request.poll.settle = std::chrono::milliseconds{static_cast<std::int64_t>(settle_ms)};
    request.poll.interval = 100ms;
    return request;
}

ChangeOutcome poll_change(const std::function<ChangeFrame()>& frame, const ChangePoll& poll,
                          const Check& check_in, const Timing& timing) {
    const Check check = or_noop(check_in);
    check();
    paced_sleep(poll.settle, check, timing);
    auto first = frame();
    if (!first) {
        throw Error(ErrorCode::PermissionDenied, "target window lost foreground focus");
    }
    const autogui::Screenshot baseline = std::move(*first);
    const auto start = timing.now();
    const auto elapsed = [&] { return timing.now() - start; };
    const auto elapsed_ms = [&] {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(elapsed()).count());
    };
    const auto event = [&](const char* reason) {
        return ChangeOutcome{std::string(reason), true, 1.0, std::nullopt, elapsed_ms()};
    };
    double max_ratio = 0.0;
    for (;;) {
        const auto spent = elapsed();
        const auto remaining = poll.timeout > spent ? poll.timeout - spent
                                                    : std::chrono::nanoseconds::zero();
        paced_sleep(std::min<std::chrono::nanoseconds>(poll.interval, remaining), check, timing);
        auto image = frame();
        if (!image) {
            return event("foreground_lost");
        }
        if (image->width() != baseline.width() || image->height() != baseline.height()) {
            return event("resized");
        }
        const auto diff = autogui::diff_frames(*image, baseline, poll.tolerance);
        max_ratio = std::max(max_ratio, diff.ratio);
        if (diff.ratio > 0.0 && diff.ratio >= poll.threshold) {
            return ChangeOutcome{std::nullopt, true, diff.ratio, diff.bounds, elapsed_ms()};
        }
        if (elapsed() >= poll.timeout) {
            return ChangeOutcome{std::nullopt, false, max_ratio, std::nullopt, elapsed_ms()};
        }
    }
}

json change_result(const ChangeOutcome& outcome) {
    json result = {
        {"changed", outcome.changed},
        {"ratio", outcome.ratio},
        {"bounds", outcome.bounds ? rect_json(*outcome.bounds) : json(nullptr)},
        {"elapsed_ms", outcome.elapsed_ms},
    };
    if (outcome.reason) {
        result["reason"] = *outcome.reason;
    }
    return result;
}

ToolResult call_change(Session& session, const std::string& name, const json& args,
                       const Check& check) {
    return call_change(session, name, args, check, Timing::real());
}

ToolResult call_change(Session& session, const std::string& /*name*/, const json& args,
                       const Check& check, const Timing& timing) {
    const auto request = parse_change(args);
    const Source source = request.target ? Source(session.target(*request.target))
                                         : Source(session.display(*request.display));
    const auto crop_rect = request.region;
    const auto capture = [&]() -> ChangeFrame {
        auto& gui = session.gui();
        autogui::Screenshot frame;
        if (const auto* window = std::get_if<autogui::Window>(&source)) {
            try {
                active(*window);
            } catch (const Error& e) {
                if (e.code() == ErrorCode::PermissionDenied) {
                    return std::nullopt;
                }
                throw;
            }
            const auto region = screen_region(gui, *window, nullptr);
            frame = capture_region(gui, nullptr, region);
        } else {
            const auto& display = std::get<Display>(source);
            display.validate();
            frame = capture_region(gui, &display, display.bounds());
        }
        if (crop_rect) {
            return crop(frame, *crop_rect);
        }
        return frame;
    };
    const auto outcome = poll_change(capture, request.poll, check, timing);
    return ToolResult{change_result(outcome)};
}

} // namespace cppautogui::native::parity
