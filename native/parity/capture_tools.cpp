#include "capture_tools.hpp"

#include "errors.hpp"
#include "png_encoder.hpp"
#include "util.hpp"

#include <autogui/dpi.hpp>
#include <autogui/error.hpp>

#include <algorithm>
#include <cstddef>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace cppautogui::native::parity {
namespace {

using autogui::Error;
using autogui::ErrorCode;
using autogui::Rect;
using nlohmann::json;

constexpr std::int64_t max_capture_pixels = 16'777'216;

// Rust png(): reject a malformed frame before encoding.
void check_frame(const autogui::Screenshot& frame) {
    const auto expected = static_cast<std::uint64_t>(frame.width()) * frame.height() * 3;
    if (frame.width() == 0 || frame.height() == 0 || frame.pixels().size() != expected) {
        throw Error(ErrorCode::InvalidArgument, "invalid frame");
    }
}

std::optional<Rect> decode_region(const Args& a) {
    const auto* raw = a.raw("region");
    if (!raw) {
        return std::nullopt;
    }
    const Args r(*raw, {"left", "top", "width", "height"}, "struct CaptureRect");
    return Rect{r.i32("left"), r.i32("top"), r.i32("width"), r.i32("height")};
}

} // namespace

json rect_json(Rect rect) {
    return {{"left", rect.left}, {"top", rect.top}, {"width", rect.width}, {"height", rect.height}};
}

json display_info(const Display& display) {
    return {
        {"device_name", display.name()},
        {"friendly_name", display.friendly_name()},
        {"id", display.id()},
        {"rect", rect_json(display.bounds())},
        {"primary", display.is_primary()},
        {"coordinates", "windows desktop physical pixels"},
    };
}

std::optional<Rect> intersect(Rect a, Rect b) noexcept {
    if (a.width <= 0 || a.height <= 0 || b.width <= 0 || b.height <= 0) {
        return std::nullopt;
    }
    const auto left = std::max<std::int64_t>(a.left, b.left);
    const auto top = std::max<std::int64_t>(a.top, b.top);
    const auto right = std::min(static_cast<std::int64_t>(a.left) + a.width,
                                static_cast<std::int64_t>(b.left) + b.width);
    const auto bottom = std::min(static_cast<std::int64_t>(a.top) + a.height,
                                 static_cast<std::int64_t>(b.top) + b.height);
    if (right > left && bottom > top) {
        return Rect{static_cast<std::int32_t>(left), static_cast<std::int32_t>(top),
                    static_cast<std::int32_t>(right - left),
                    static_cast<std::int32_t>(bottom - top)};
    }
    return std::nullopt;
}

bool contains(Rect rect, std::int64_t x, std::int64_t y) noexcept {
    return x >= rect.left && y >= rect.top && x < static_cast<std::int64_t>(rect.left) + rect.width &&
           y < static_cast<std::int64_t>(rect.top) + rect.height;
}

autogui::Screenshot crop(const autogui::Screenshot& frame, Rect rect) {
    constexpr auto int_max = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    if (frame.width() > int_max) {
        throw Error(ErrorCode::InvalidArgument, "image width is too large");
    }
    if (frame.height() > int_max) {
        throw Error(ErrorCode::InvalidArgument, "image height is too large");
    }
    const auto clipped = intersect(rect, Rect{0, 0, static_cast<std::int32_t>(frame.width()),
                                              static_cast<std::int32_t>(frame.height())});
    if (!clipped) {
        throw Error(ErrorCode::InvalidArgument, "region does not intersect image");
    }
    const auto stride = static_cast<std::size_t>(frame.width()) * 3;
    const auto row = static_cast<std::size_t>(clipped->width) * 3;
    const auto& pixels = frame.pixels();
    if (pixels.size() < stride * frame.height()) {
        throw Error(ErrorCode::InvalidArgument, "invalid frame");
    }
    std::vector<std::uint8_t> out;
    out.reserve(row * static_cast<std::size_t>(clipped->height));
    for (std::int32_t y = clipped->top; y < clipped->top + clipped->height; ++y) {
        const auto start = static_cast<std::size_t>(y) * stride +
                           static_cast<std::size_t>(clipped->left) * 3;
        out.insert(out.end(), pixels.begin() + static_cast<std::ptrdiff_t>(start),
                   pixels.begin() + static_cast<std::ptrdiff_t>(start + row));
    }
    return autogui::Screenshot(static_cast<std::uint32_t>(clipped->width),
                               static_cast<std::uint32_t>(clipped->height), std::move(out));
}

void check_max_width(std::optional<std::uint32_t> max_width) {
    if (max_width && (*max_width < 256 || *max_width > 16'384)) {
        throw Error(ErrorCode::InvalidArgument, "max_width must be 256..16384");
    }
}

void image_metadata(json& metadata, autogui::Size image, Rect region) {
    metadata["image"] = {{"width", image.width}, {"height", image.height}};
    metadata["scale"] =
        static_cast<double>(image.width) / static_cast<double>(std::max(region.width, 1));
}

void safety(autogui::AutoGui& gui) {
    const autogui::DpiGuard dpi;
    gui.check_safety();
}

void active(const autogui::Window& window) {
    if (!window.is_active() || window.is_minimized()) {
        throw Error(ErrorCode::PermissionDenied, "target window lost foreground focus");
    }
}

Rect screen_region(autogui::AutoGui& gui, const autogui::Window& window, const Display* display) {
    Rect bounds{};
    if (display) {
        display->validate();
        bounds = display->bounds();
    } else {
        const autogui::DpiGuard dpi;
        const auto size = gui.size();
        bounds = Rect{0, 0, size.width, size.height};
    }
    const auto region = intersect(window.box_rect(), bounds);
    if (!region) {
        throw Error(ErrorCode::InvalidArgument,
                    "target window is outside the selected display (default: primary)");
    }
    return *region;
}

autogui::Screenshot capture_region(autogui::AutoGui& gui, const Display* display, Rect region) {
    if (!display) {
        const autogui::DpiGuard dpi;
        return gui.screenshot(region);
    }
    // AutoGui::screenshot_display_region: safety check, capture, safety
    // check and the configured pause.
    safety(gui);
    auto frame = display->capture(region);
    safety(gui);
    if (gui.settings().pause.count() > 0) {
        std::this_thread::sleep_for(gui.settings().pause);
    }
    return frame;
}

// Encodes `frame`, makes it the session's single-use proof and returns the
// metadata both capture tools share, merged into `metadata`.
ToolResult issue_capture(Session& session, autogui::Screenshot frame, Rect bounds, Rect region,
                         std::optional<std::string> target, std::optional<std::string> display,
                         std::optional<std::uint32_t> max_width, json metadata,
                         const Check& check) {
    check();
    check_frame(frame);
    const auto id = session.next_capture_id();
    const auto taken = session.now();
    auto encoded = encode_png(frame, max_width);
    metadata["region"] = rect_json(region);
    metadata["coordinates"] = "windows desktop physical pixels";
    metadata["capture_id"] = id;
    metadata["expires_in_seconds"] = 60;
    metadata["single_use"] = true;
    image_metadata(metadata, encoded.image, region);
    session.capture = CaptureProof{id,     std::move(target), std::move(display), bounds,
                                   region, std::move(frame),  encoded.image,      taken};
    return ToolResult{std::move(metadata), std::move(encoded.png_base64)};
}

ToolResult display_capture(Session& session, const json& args, const Check& check) {
    const Args a(args, {"display", "region", "max_width"}, "struct DisplayCapture");
    const auto key = a.string("display");
    const auto requested = decode_region(a);
    const auto max_width = a.opt_u32("max_width");
    const auto display = session.display(key);
    const Rect region = requested.value_or(display.bounds());
    if (region.width <= 0 || region.height <= 0 ||
        static_cast<std::int64_t>(region.width) * region.height > max_capture_pixels) {
        throw Error(ErrorCode::InvalidArgument,
                    "capture region must be positive and at most 16 megapixels");
    }
    check_max_width(max_width);
    check();
    auto frame = capture_region(session.gui(), &display, region);
    // Screen-level proof: no window, bounds are the captured region.
    return issue_capture(session, std::move(frame), region, region, std::nullopt, key, max_width,
                         {{"display", key},
                          {"device_name", display.name()},
                          {"pointer_coordinates",
                           "image-relative pixels of the returned PNG; origin at its "
                           "top-left; use with display (not target)"}},
                         check);
}

ToolResult capture_window(Session& session, const json& args, const Check& check) {
    const Args a(args, {"target", "display", "max_width"}, "struct Target");
    const auto target = a.string("target");
    const auto display_key = a.opt_string("display");
    const auto max_width = a.opt_u32("max_width");
    check_max_width(max_width);
    std::optional<Display> display;
    if (display_key) {
        display = session.display(*display_key);
    }
    const auto window = session.target(target);
    const Display* on = display ? &*display : nullptr;
    session.activate(window, check);
    active(window);
    const auto bounds = window.box_rect();
    check();
    const auto region = screen_region(session.gui(), window, on);
    if (static_cast<std::int64_t>(region.width) * region.height > max_capture_pixels) {
        throw Error(ErrorCode::InvalidArgument, "capture exceeds 16 megapixels; resize window");
    }
    auto frame = capture_region(session.gui(), on, region);
    active(window);
    if (bounds != window.box_rect()) {
        throw Error(ErrorCode::InvalidArgument, "window moved during capture; retry");
    }
    return issue_capture(session, std::move(frame), bounds, region, target, display_key, max_width,
                         {{"target", target},
                          {"display", nullable(display_key)},
                          {"pointer_coordinates",
                           "image-relative pixels of the returned PNG; origin at its top-left"}},
                         check);
}

ToolResult call_capture(Session& session, const std::string& name, const json& args,
                        const Check& check) {
    if (name == "display_capture") {
        return display_capture(session, args, check);
    }
    if (name == "capture") {
        return capture_window(session, args, check);
    }
    throw Error(ErrorCode::InvalidArgument, "unknown tool");
}

} // namespace cppautogui::native::parity
