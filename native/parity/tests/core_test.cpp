// Tests for the session core, capture and pointer modules. Ports the Rust
// unit tests of rsautogui mcp/session.rs, input.rs, pointer.rs, capture.rs,
// errors.rs, src/display.rs, src/dpi.rs and src/mouse.rs that run without
// injecting input. Desktop access is read-only (enumerate displays/windows,
// capture pixels); pointer code paths are exercised up to, never into,
// input, and the AutoGui used by input paths is a FakeBackend.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objidl.h>
#include <wincodec.h>

#include "../capture_tools.hpp"
#include "../errors.hpp"
#include "../module_state.hpp"
#include "../png_encoder.hpp"
#include "../pointer_tools.hpp"
#include "../session.hpp"

#include <autogui/backend.hpp>
#include <autogui/dpi.hpp>
#include <autogui/error.hpp>

#include <chrono>
#include <cstdio>
#include <memory>
#include <set>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace parity = cppautogui::native::parity;
using autogui::Error;
using autogui::ErrorCode;
using autogui::MouseButton;
using autogui::Point;
using autogui::Rect;
using autogui::Rgb;
using autogui::Screenshot;
using nlohmann::json;
using parity::CaptureProof;
using parity::Session;
using std::chrono::milliseconds;
using std::chrono::seconds;
using Clock = std::chrono::steady_clock;

int failures = 0;
int checks = 0;

void check(bool ok, std::string_view what,
           std::source_location where = std::source_location::current()) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL line %u: %.*s\n", static_cast<unsigned>(where.line()),
                    static_cast<int>(what.size()), what.data());
    }
}

// "ok", "decode" (std::invalid_argument), an autogui error code name or "other".
template <class F> std::string outcome(F&& f) {
    try {
        f();
        return "ok";
    } catch (const Error& e) {
        return autogui::error_code_name(e.code());
    } catch (const std::invalid_argument&) {
        return "decode";
    } catch (...) {
        return "other";
    }
}

template <class F> std::string message_of(F&& f) {
    try {
        f();
    } catch (const std::exception& e) {
        return e.what();
    }
    return {};
}

template <class F> parity::ToolError report_of(F&& f) {
    try {
        f();
    } catch (...) {
        return parity::report(std::current_exception());
    }
    return parity::ToolError{"none", "", "", false};
}

std::unique_ptr<autogui::Backend> make_fake(autogui::FakeBackend*& raw, std::int32_t w,
                                            std::int32_t h) {
    auto fake = std::make_unique<autogui::FakeBackend>(w, h);
    raw = fake.get();
    return fake;
}

CaptureProof window_proof(Clock::time_point now) {
    return CaptureProof{"c1",
                        std::string("w1-0"),
                        std::nullopt,
                        Rect{10, 10, 20, 20},
                        Rect{10, 10, 20, 20},
                        Screenshot::solid(20, 20, Rgb{1, 2, 3}),
                        autogui::Size{20, 20},
                        now};
}

// rsautogui session.rs `session()`: one window proof, a gui that must stay unused.
struct Fixture {
    autogui::FakeBackend* fake{};
    autogui::AutoGui gui;
    autogui::stop::StopLatch stop;
    Clock::time_point now{Clock::now()};
    Session session;

    Fixture() : gui(make_fake(fake, 200, 100)), session(gui, stop, [this] { return now; }) {
        gui.settings_mut().pause = milliseconds{0};
        session.capture = window_proof(now);
    }
    [[nodiscard]] bool untouched() const { return fake->events().empty(); }
};

// ---------------------------------------------------------------- input.rs

CaptureProof input_proof(Clock::time_point now) {
    return CaptureProof{"c1",
                        std::string("w1-0"),
                        std::nullopt,
                        Rect{-100, 50, 100, 80},
                        Rect{-100, 50, 100, 80},
                        Screenshot::solid(100, 80, Rgb{1, 2, 3}),
                        autogui::Size{100, 80},
                        now};
}

CaptureProof display_proof(Clock::time_point now) {
    return CaptureProof{"c2",
                        std::nullopt,
                        std::string("d1-0"),
                        Rect{1920, -200, 300, 200},
                        Rect{1920, -200, 300, 200},
                        Screenshot::solid(300, 200, Rgb{1, 2, 3}),
                        autogui::Size{300, 200},
                        now};
}

const std::optional<std::string> w10{"w1-0"};
const std::optional<std::string> d10{"d1-0"};
const std::optional<std::string> none{};

void path_durations_split_by_length_and_fall_back_to_equal() {
    using std::chrono::nanoseconds;
    const std::vector<Point> pts{{0, 0}, {30, 40}, {30, 60}};
    const auto parts = parity::path_durations(pts, milliseconds{700});
    check(parts == std::vector<nanoseconds>{milliseconds{500}, milliseconds{200}}, "700ms split 500/200");
    const std::vector<Point> still{{3, 3}, {3, 3}, {3, 3}};
    check(parity::path_durations(still, milliseconds{600}) ==
              std::vector<nanoseconds>{milliseconds{300}, milliseconds{300}},
          "zero-length split equally");
}

void capture_binding_expiry_and_half_open_coordinates() {
    const auto now = Clock::now();
    auto p = input_proof(now);
    check(p.point(w10, none, "c1", 0, 0, now) == Point{-100, 50}, "origin maps to region origin");
    check(p.point(w10, none, "c1", 99, 79, now) == Point{-1, 129}, "last pixel");
    struct Case {
        const char* target;
        const char* id;
        int x;
        int y;
    };
    for (const auto& c : {Case{"w2-0", "c1", 1, 1}, Case{"w1-0", "c0", 1, 1},
                          Case{"w1-0", "c1", -1, 0}, Case{"w1-0", "c1", 100, 0},
                          Case{"w1-0", "c1", 0, 80}}) {
        check(outcome([&] { (void)p.point(std::string(c.target), none, c.id, c.x, c.y, now); }) ==
                  "invalid_argument",
              "binding/half-open rejection");
    }
    check(outcome([&] { (void)p.point(w10, none, "c1", 1, 1, now + seconds{61}); }) ==
              "invalid_argument",
          "expired after 60s");
    check(message_of([&] { (void)p.point(w10, none, "c1", 1, 1, now + seconds{60}); }) ==
              "capture expired; capture again",
          "60s is already expired (>=)");
    check(outcome([&] { (void)p.point(w10, none, "c1", 1, 1, now + seconds{59}); }) == "ok",
          "59s is fresh");
    p.region.left = std::numeric_limits<std::int32_t>::max() - 1;
    check(outcome([&] { (void)p.point(w10, none, "c1", 2, 1, now); }) == "invalid_argument",
          "coordinate overflow rejected");
}

void downscaled_proof_maps_image_pixels_into_the_region() {
    const auto now = Clock::now();
    auto d = display_proof(now);
    d.image = autogui::Size{100, 67};
    const auto at = [&](int x, int y) { return d.point(none, d10, "c2", x, y, now); };
    check(at(0, 0) == Point{1921, -199}, "downscaled origin");
    check(at(50, 33) == Point{2071, -100}, "downscaled middle");
    check(at(99, 66) == Point{2218, -2}, "downscaled last");
    for (const auto& [x, y] : std::vector<std::pair<int, int>>{{100, 0}, {0, 67}, {-1, 0}, {299, 199}}) {
        check(outcome([&] { (void)at(x, y); }) == "invalid_argument", "outside downscaled image");
    }
    for (int v = 0; v < 100; ++v) {
        const auto mapped = parity::scale_axis(v, 100, 300);
        check(mapped >= 0 && mapped < 300, "scale_axis inside region");
        check(mapped >= parity::scale_axis(v > 0 ? v - 1 : 0, 100, 300), "scale_axis monotonic");
    }
    check(parity::scale_axis(7, 300, 300) == 7, "unscaled axis is identity");
}

void display_proof_binds_display_and_rejects_target_mixups() {
    const auto now = Clock::now();
    const auto d = display_proof(now);
    check(d.point(none, d10, "c2", 0, 0, now) == Point{1920, -200}, "display origin");
    check(d.point(none, d10, "c2", 299, 199, now) == Point{2219, -1}, "display last pixel");
    using Opt = std::optional<std::string>;
    for (const auto& [t, dk] : std::vector<std::pair<Opt, Opt>>{
             {none, Opt("d1-1")}, {none, Opt("d2-0")}, {w10, none}, {w10, d10}, {none, none}}) {
        check(outcome([&] { (void)d.point(t, dk, "c2", 1, 1, now); }) == "invalid_argument",
              "display proof mixups rejected");
    }
    check(outcome([&] { (void)d.point(none, d10, "c2", 300, 0, now); }) != "ok", "x=300 outside");
    const auto w = input_proof(now);
    for (const auto& [t, dk] : std::vector<std::pair<Opt, Opt>>{{none, d10}, {w10, d10}, {none, none}}) {
        check(outcome([&] { (void)w.point(t, dk, "c1", 1, 1, now); }) == "invalid_argument",
              "window proof mixups rejected");
    }
    check(outcome([&] { (void)d.point(none, d10, "c2", 1, 1, now + seconds{61}); }) != "ok",
          "expired display proof");
    const auto point = d.point(none, d10, "c2", 150, 100, now);
    const auto patch = parity::proof_patch(d, point);
    check(patch.region.width == 32 && patch.region.height == 32, "32x32 patch");
    check(patch.pixels.width() == 32, "patch pixels 32 wide");
}

void drag_endpoints_map_through_the_same_proof() {
    const auto now = Clock::now();
    const auto p = input_proof(now);
    const auto start = p.point(w10, none, "c1", 10, 20, now);
    const auto end = p.point(w10, none, "c1", 90, 70, now);
    check(start == Point{-90, 70} && end == Point{-10, 120}, "drag endpoints");
    check(outcome([&] { (void)p.point(w10, none, "c1", 100, 70, now); }) != "ok", "to_x outside");
    check(outcome([&] { (void)p.point(w10, none, "c1", 90, -1, now); }) != "ok", "to_y outside");
    const auto path = parity::drag_path(start, end, 3);
    check(path.size() == 3 && path.back() == end, "3 steps ending at destination");
    bool inside = true;
    for (const auto q : path) {
        inside = inside && parity::contains(p.bounds, q.x, q.y);
    }
    check(inside, "path stays inside bounds");
    check(parity::drag_path(start, end, 0) == std::vector<Point>{end}, "0 steps -> destination");
}

void button_names() {
    check(parity::parse_button(std::nullopt) == MouseButton::Left, "default left");
    check(parity::parse_button(std::string("right")) == MouseButton::Right, "right");
    check(parity::parse_button(std::string("middle")) == MouseButton::Middle, "middle");
    check(outcome([] { (void)parity::parse_button(std::string("Left")); }) == "invalid_argument",
          "case-sensitive");
    check(outcome([] { (void)parity::parse_button(std::string("x1")); }) == "invalid_argument",
          "x1 rejected");
    check(parity::button_name(MouseButton::Middle) == "middle", "button name");
}

void nonempty_edge_patches_and_changed_pixels() {
    const auto now = Clock::now();
    const auto p = input_proof(now);
    for (const auto& [x, y] : std::vector<std::pair<int, int>>{{0, 0}, {99, 0}, {0, 79}, {99, 79}, {50, 40}}) {
        const auto point = p.point(w10, none, "c1", x, y, now);
        auto patch = parity::proof_patch(p, point);
        check(patch.region.width > 0 && patch.region.height > 0, "patch nonempty");
        check(patch.region.width <= 32 && patch.region.height <= 32, "patch at most 32x32");
        check(parity::intersect(patch.region, p.region) == patch.region, "patch inside region");
        patch.pixels.set_pixel(0, 0, Rgb{4, 5, 6});
        check(parity::proof_patch(p, point).pixels != patch.pixels, "changed pixel detected");
    }
}

void sliced_sleep_polls_every_slice_and_stops_on_error() {
    int polls = 0;
    parity::sleep_sliced(milliseconds{0}, [&] { ++polls; });
    check(polls == 1, "zero sleep polls once");
    polls = 0;
    auto start = Clock::now();
    parity::sleep_sliced(milliseconds{100}, [&] { ++polls; });
    check(Clock::now() - start >= milliseconds{100}, "slept the full duration");
    check(polls >= 8, "polled at least every 16 ms");
    polls = 0;
    start = Clock::now();
    const auto result = outcome([&] {
        parity::sleep_sliced(seconds{5}, [&] {
            if (++polls == 3) {
                throw Error(ErrorCode::FailSafe, "fail-safe triggered at corner (0, 0)");
            }
        });
    });
    check(result == "fail_safe" && polls == 3, "first poll error stops the sleep");
    check(Clock::now() - start < seconds{1}, "stopped promptly");
}

void unicode_batches_and_stop_on_cancel_or_focus_error() {
    const std::vector<std::string> cycle{"中", "🙂", "\n", "\t", "é"};
    for (const int count : {0, 31, 32, 33, 1000}) {
        std::string input;
        for (int i = 0; i < count; ++i) {
            input += cycle[static_cast<std::size_t>(i) % cycle.size()];
        }
        std::vector<std::string> chunks;
        parity::type_chunks(input, [&](std::string_view part) { chunks.emplace_back(part); });
        std::string joined;
        bool small = true;
        for (const auto& c : chunks) {
            joined += c;
            int cps = 0;
            for (const unsigned char ch : c) {
                cps += (ch & 0xC0) != 0x80 ? 1 : 0;
            }
            small = small && cps <= 32;
        }
        check(joined == input, "chunks rejoin to the input");
        check(chunks.size() == static_cast<std::size_t>((count + 31) / 32), "chunk count");
        check(small, "chunks at most 32 code points");
    }
    int calls = 0;
    const auto result = outcome([&] {
        parity::type_chunks(std::string(1000, 'x'), [&](std::string_view) {
            if (++calls == 2) {
                throw Error(ErrorCode::PermissionDenied, "focus lost");
            }
        });
    });
    check(result == "permission_denied" && calls == 2, "send error stops chunking");
}

// ---------------------------------------------------------------- mouse.rs

void drag_path_event_order_and_limits() {
    autogui::FakeBackend* fake{};
    autogui::AutoGui gui(make_fake(fake, 200, 100));
    gui.settings_mut().pause = milliseconds{0};
    gui.settings_mut().failsafe = false;
    gui.settings_mut().stop_key = false;
    parity::gui_drag_path(gui, {{10, 10}, {50, 10}, {50, 30}}, milliseconds{0}, MouseButton::Left);
    check(fake->events() == std::vector<std::string>{"move 10,10", "button Left down", "move 50,10",
                                                      "move 50,30", "button Left up"},
          "drag_path event order");
    check(outcome([&] {
              parity::gui_drag_path(gui, {{10, 10}}, milliseconds{0}, MouseButton::Left);
          }) == "invalid_argument",
          "one point rejected");
    std::vector<Point> many;
    for (int i = 0; i < 257; ++i) {
        many.push_back(Point{i % 100 + 1, 10});
    }
    check(outcome([&] { parity::gui_drag_path(gui, many, milliseconds{0}, MouseButton::Left); }) ==
              "invalid_argument",
          "257 points rejected");
    many.pop_back();
    check(outcome([&] { parity::gui_drag_path(gui, many, milliseconds{0}, MouseButton::Left); }) ==
              "ok",
          "256 points accepted");
    check(gui.settings().pause == milliseconds{0}, "pause restored");
}

void drag_path_releases_button_after_stop() {
    Fixture f;
    const auto result = outcome([&] {
        parity::gui_drag_path(f.gui, {{10, 10}, {50, 10}}, milliseconds{0}, MouseButton::Left,
                              [&] {
                                  if (f.fake->events().size() == 2) {
                                      f.stop.trip();
                                  }
                                  f.stop.check();
                              });
    });
    check(result == "stopped", "drag path observed the connection stop");
    check(f.fake->events() == std::vector<std::string>{"move 10,10", "button Left down",
                                                     "button Left up"},
          "an interrupted drag releases its button without moving to the next point");
}

void drag_path_releases_button_when_failsafe_trips_mid_path() {
    autogui::FakeBackend* fake{};
    autogui::AutoGui gui(make_fake(fake, 200, 100));
    gui.settings_mut().pause = milliseconds{7};
    gui.settings_mut().failsafe = true;
    gui.settings_mut().stop_key = false;
    fake->set_pos(Point{100, 50});
    const auto result = outcome([&] {
        parity::gui_drag_path(gui, {{100, 50}, {0, 0}, {150, 50}}, milliseconds{0},
                              MouseButton::Left);
    });
    check(result == "fail_safe", "fail-safe trips mid path");
    const auto events = fake->events();
    int downs = 0;
    int ups = 0;
    for (const auto& e : events) {
        downs += e == "button Left down" ? 1 : 0;
        ups += e == "button Left up" ? 1 : 0;
    }
    check(!events.empty() && events.back() == "button Left up", "button released last");
    check(downs == 1 && ups == 1, "one down, one up");
    check(gui.settings().pause == milliseconds{7}, "pause restored after error");
}

// ---------------------------------------------------------------- capture.rs

Screenshot synthetic_frame(std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> pixels;
    pixels.reserve(static_cast<std::size_t>(width) * height * 3);
    std::uint32_t seed = 0x2545'f491U;
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            seed = seed * 1'664'525U + 1'013'904'223U;
            const auto noise = static_cast<std::uint8_t>(seed >> 28);
            std::array<std::uint8_t, 3> px{};
            if (x >= width / 2 && y >= height / 2) {
                px = {static_cast<std::uint8_t>(x * 200 / width + noise),
                      static_cast<std::uint8_t>(y * 200 / height + noise),
                      static_cast<std::uint8_t>(120 + noise)};
            } else if (y < 32) {
                px = {static_cast<std::uint8_t>(x * 255 / width), 80, 160};
            } else if ((y / 18) % 3 == 0 && (x / 7 + y) % 5 < 2 && x % 600 < 520) {
                px = {20, 20, 20};
            } else if (x < 280) {
                px = {243, 243, 243};
            } else {
                px = {255, 255, 255};
            }
            pixels.insert(pixels.end(), px.begin(), px.end());
        }
    }
    return Screenshot(width, height, std::move(pixels));
}

std::vector<std::uint8_t> base64_decode(std::string_view text) {
    std::vector<std::uint8_t> out;
    std::uint32_t buffer = 0;
    int bits = 0;
    for (const char c : text) {
        int v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        if (v < 0) continue;
        buffer = (buffer << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((buffer >> bits) & 0xFF));
        }
    }
    return out;
}

struct Release {
    void operator()(IUnknown* object) const noexcept { object->Release(); }
};
template <class T> using Com = std::unique_ptr<T, Release>;

// Decodes a base64 PNG to RGB8 with WIC (independent of the encoder path).
std::optional<Screenshot> decode_png(std::string_view base64) {
    const auto bytes = base64_decode(base64);
    if (bytes.size() < 8 || bytes[1] != 'P' || bytes[2] != 'N' || bytes[3] != 'G') {
        return std::nullopt;
    }
    IWICImagingFactory* raw_factory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IWICImagingFactory, reinterpret_cast<void**>(&raw_factory)))) {
        return std::nullopt;
    }
    const Com<IWICImagingFactory> factory{raw_factory};
    IWICStream* raw_stream = nullptr;
    if (FAILED(factory->CreateStream(&raw_stream))) {
        return std::nullopt;
    }
    const Com<IWICStream> stream{raw_stream};
    std::vector<BYTE> copy(bytes.begin(), bytes.end());
    if (FAILED(stream->InitializeFromMemory(copy.data(), static_cast<DWORD>(copy.size())))) {
        return std::nullopt;
    }
    IWICBitmapDecoder* raw_decoder = nullptr;
    if (FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr,
                                                WICDecodeMetadataCacheOnDemand, &raw_decoder))) {
        return std::nullopt;
    }
    const Com<IWICBitmapDecoder> decoder{raw_decoder};
    IWICBitmapFrameDecode* raw_frame = nullptr;
    if (FAILED(decoder->GetFrame(0, &raw_frame))) {
        return std::nullopt;
    }
    const Com<IWICBitmapFrameDecode> frame{raw_frame};
    IWICFormatConverter* raw_converter = nullptr;
    if (FAILED(factory->CreateFormatConverter(&raw_converter))) {
        return std::nullopt;
    }
    const Com<IWICFormatConverter> converter{raw_converter};
    if (FAILED(converter->Initialize(frame.get(), GUID_WICPixelFormat24bppRGB,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
        return std::nullopt;
    }
    UINT w = 0;
    UINT h = 0;
    converter->GetSize(&w, &h);
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(w) * h * 3);
    if (FAILED(converter->CopyPixels(nullptr, w * 3, static_cast<UINT>(pixels.size()),
                                     pixels.data()))) {
        return std::nullopt;
    }
    return Screenshot(w, h, std::move(pixels));
}

void png_result_is_lossless() {
    const auto frame = synthetic_frame(64, 48);
    const auto encoded = parity::encode_png(frame, std::nullopt);
    check(encoded.image == autogui::Size{64, 48}, "unscaled PNG size");
    const auto decoded = decode_png(encoded.png_base64);
    check(decoded.has_value() && *decoded == frame, "PNG round-trips losslessly");
    std::vector<std::uint8_t> short_pixels(frame.pixels().begin(), frame.pixels().end() - 1);
    check(outcome([&] {
              Screenshot bad(64, 48, std::move(short_pixels));
              (void)parity::encode_png(bad, std::nullopt);
          }) == "invalid_argument",
          "malformed frame rejected");
}

void max_width_downscales_only_wider_frames_and_rejects_bad_values() {
    const auto frame = synthetic_frame(1000, 601);
    check(parity::agent_image_size(1000, 601, std::nullopt) == autogui::Size{1000, 601}, "no max_width");
    check(parity::agent_image_size(1000, 601, 1000U) == autogui::Size{1000, 601}, "equal max_width");
    check(parity::agent_image_size(1000, 601, 4096U) == autogui::Size{1000, 601}, "never upscales");
    const auto small = parity::encode_png(frame, 500U);
    check(small.image == autogui::Size{500, 301}, "downscaled to 500x301");
    const auto decoded = decode_png(small.png_base64);
    check(decoded && decoded->width() == 500 && decoded->height() == 301 &&
              decoded->pixels().size() == 500U * 301U * 3U,
          "downscaled PNG decodes to 500x301");
    const auto same = parity::encode_png(frame, 1000U);
    const auto same_decoded = decode_png(same.png_base64);
    check(same_decoded && *same_decoded == frame, "max_width >= width keeps the frame");
    for (const std::uint32_t bad : {0U, 255U, 16'385U}) {
        check(outcome([&] { parity::check_max_width(bad); }) == "invalid_argument",
              "bad max_width rejected");
    }
    check(outcome([] { parity::check_max_width(std::nullopt); }) == "ok", "no max_width ok");
    check(outcome([] { parity::check_max_width(256U); }) == "ok" &&
              outcome([] { parity::check_max_width(16'384U); }) == "ok",
          "range bounds inclusive");
    json metadata = json::object();
    parity::image_metadata(metadata, small.image, Rect{0, 0, 1000, 601});
    check(metadata["image"] == json{{"width", 500}, {"height", 301}}, "image metadata");
    check(metadata["scale"] == json(0.5), "scale metadata");
    check(metadata.dump().find("\"scale\":0.5") != std::string::npos, "scale serialized as 0.5");
}

// ---------------------------------------------------------------- display.rs / dpi.rs

void negative_bounds_include_first_pixel_and_exclude_end() {
    const parity::Display display(1, "test", "test", Rect{-1920, -1080, 1920, 1080}, false);
    check(display.contains(Point{-1920, -1080}) && display.contains(Point{-1, -1}), "inside");
    for (const auto p : {Point{-1921, -1}, Point{-1, -1081}, Point{0, -1}, Point{-1, 0}}) {
        check(!display.contains(p), "outside half-open bounds");
    }
    for (const auto r : {Rect{-1921, -1080, 2, 2}, Rect{-1, -1, 2, 2}, Rect{-1, -1, 0, 1}}) {
        check(outcome([&] { (void)display.capture(r); }) == "invalid_argument",
              "invalid region rejected before native capture");
    }
}

bool thread_is_pmv2() {
    return AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(),
                                        DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE;
}

void nested_dpi_scopes_restore_the_callers_context() {
    const auto original = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
    {
        const autogui::DpiGuard outer;
        {
            const autogui::DpiGuard inner;
            check(thread_is_pmv2(), "inner guard is per-monitor v2");
        }
        check(thread_is_pmv2(), "outer guard still per-monitor v2");
    }
    check(AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(),
                                       DPI_AWARENESS_CONTEXT_UNAWARE) != FALSE,
          "caller context restored");
    SetThreadDpiAwarenessContext(original);
}

// Read-only probe of the real desktop.
void real_displays_enumerate_validate_and_capture() {
    const auto displays = parity::Display::all();
    check(!displays.empty(), "at least one display");
    int primaries = 0;
    for (const auto& d : displays) {
        primaries += d.is_primary() ? 1 : 0;
        check(d.bounds().width > 0 && d.bounds().height > 0, "display has a mode");
        check(d.name().rfind("\\\\.\\DISPLAY", 0) == 0, "GDI device name");
        check(!d.friendly_name().empty(), "friendly name or fallback");
        check(outcome([&] { d.validate(); }) == "ok", "fresh snapshot validates");
    }
    check(primaries == 1, "exactly one primary display");
    const parity::Display moved(displays.front().id(), displays.front().name(),
                                displays.front().friendly_name(),
                                Rect{displays.front().bounds().left + 1, displays.front().bounds().top,
                                     displays.front().bounds().width, displays.front().bounds().height},
                                displays.front().is_primary());
    check(message_of([&] { moved.validate(); }) ==
              "selected display disconnected or changed; enumerate displays again",
          "changed topology fails closed");
    autogui::AutoGui real;
    for (const auto& d : displays) {
        if (!d.is_primary()) {
            continue;
        }
        const autogui::DpiGuard dpi;
        const auto size = real.size();
        check(d.bounds() == Rect{0, 0, size.width, size.height},
              "primary bounds equal the SDK size in physical pixels");
        // The SDK primary-monitor capture and the display capture agree
        // (retry: the desktop may repaint between the two reads).
        const Rect region{d.bounds().left, d.bounds().top, 64, 48};
        bool equal = false;
        for (int attempt = 0; attempt < 5 && !equal; ++attempt) {
            equal = d.capture(region) == real.screenshot(region);
        }
        check(equal, "display capture equals SDK capture of the same region");
    }
}

// ---------------------------------------------------------------- session.rs

void invalid_pointer_attempts_consume_latest_capture_without_input() {
    const std::vector<std::pair<const char*, json>> cases{
        {"click_at", {{"target", "w2-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}}},
        {"click_at", {{"target", "w1-0"}, {"capture_id", "c0"}, {"x", 1}, {"y", 1}}},
        {"click_at", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 20}, {"y", 1}}},
        {"click_at", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"extra", true}}},
        {"scroll", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"clicks", 0}}},
        {"scroll", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"clicks", 101}}},
        {"click_at", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"button", "back"}}},
        {"click_at", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"clicks", 0}}},
        {"click_at", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"clicks", 4}}},
        {"click_at", {{"display", "d1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}}},
        {"click_at", {{"target", "w1-0"}, {"display", "d1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}}},
        {"click_at", {{"capture_id", "c1"}, {"x", 1}, {"y", 1}}},
        {"pointer_move", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 20}, {"y", 1}}},
        {"pointer_move", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"button", "left"}}},
        {"drag", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"to_x", 20}, {"to_y", 1}}},
        {"drag", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"to_x", 1}, {"to_y", -1}}},
        {"drag", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"to_x", 2}, {"to_y", 2}, {"duration_ms", 5001}}},
        {"drag", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"to_x", 2}, {"to_y", 2}, {"button", "x"}}},
        // Valid arguments, but the target was never listed in this session.
        {"drag", {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}, {"to_x", 2}, {"to_y", 2}}},
    };
    for (const auto& [name, args] : cases) {
        Fixture f;
        check(outcome([&] { (void)f.session.call(name, args); }) != "ok", std::string(name) + " accepted " + args.dump());
        check(!f.session.capture.has_value(), "attempt consumed the proof");
        check(f.untouched(), "no input sent");
        check(message_of([&] { (void)f.session.call(name, args); }) ==
                  "no unused capture; call capture or display_capture first",
              "second attempt has no proof");
        check(outcome([&] { (void)f.session.call(name, args); }) == "invalid_argument",
              "second attempt is InvalidArgument");
    }
}

void other_tool_calls_invalidate_capture_even_if_arguments_fail() {
    for (const char* name : {"windows_list", "displays_list", "capture", "display_capture",
                             "window_control", "window_to_display", "locate", "click_image",
                             "type_text", "paste_text", "hotkey", "window_wait", "app_launch"}) {
        Fixture f;
        check(outcome([&] { (void)f.session.call(name, json{{"extra", true}}); }) != "ok",
              std::string(name) + " accepted extra");
        check(!f.session.capture.has_value(), std::string(name) + " kept the proof");
        check(f.untouched(), "no input sent");
    }
}

void drag_path_and_paste_reject_bad_arguments_without_input() {
    json many = json::array();
    for (int i = 0; i < 257; ++i) {
        many.push_back({{"x", i % 10 + 1}, {"y", 1}});
    }
    const json two = json::array({{{"x", 1}, {"y", 1}}, {{"x", 2}, {"y", 2}}});
    const std::vector<std::pair<const char*, json>> cases{
        {"drag_path", {{"target", "w1-0"}, {"capture_id", "c1"}, {"points", json::array({{{"x", 1}, {"y", 1}}})}}},
        {"drag_path", {{"target", "w1-0"}, {"capture_id", "c1"}, {"points", many}}},
        {"drag_path", {{"target", "w1-0"}, {"capture_id", "c1"}, {"points", json::array({{{"x", 1}, {"y", 1}}, {{"x", 2}, {"y", 2}, {"z", 3}}})}}},
        {"drag_path", {{"target", "w1-0"}, {"capture_id", "c1"}, {"points", two}, {"duration_ms", 10001}}},
        {"drag_path", {{"target", "w1-0"}, {"capture_id", "c1"}, {"points", two}, {"button", "x"}}},
        {"drag_path", {{"target", "w1-0"}, {"capture_id", "c1"}, {"points", two}}},
        {"drag_path", {{"target", "w1-0"}, {"capture_id", "c1"}, {"points", "not-a-list"}}},
        {"paste_text", {{"target", "w1-0"}, {"text", std::string(20'001, 'a')}}},
        {"paste_text", {{"target", "w1-0"}, {"text", "hi"}, {"extra", true}}},
        {"paste_text", {{"target", "w1-0"}, {"text", "hi"}}},
    };
    for (const auto& [name, args] : cases) {
        Fixture f;
        check(outcome([&] { (void)f.session.call(name, args); }) != "ok", std::string(name) + " accepted");
        check(!f.session.capture.has_value(), "proof consumed");
        check(f.untouched(), "no input sent");
    }
    Fixture f;
    check(message_of([&] {
              (void)f.session.call("drag_path", {{"target", "w1-0"}, {"capture_id", "c1"},
                                                 {"points", json::array({{{"x", 1}, {"y", 1}}, {{"x", 2}, {"y", 2}, {"z", 3}}})}});
          }) == "invalid tool arguments: unknown field `z`, expected `x` or `y`",
          "nested unknown field wording");
}

void stop_latch_refuses_input_tools_but_not_observation() {
    Fixture f;
    f.stop.trip();
    for (const char* name : {"click_at", "type_text", "hotkey", "run", "ui_click", "paste_text",
                             "drag_path", "window_control", "app_launch", "locate"}) {
        check(outcome([&] { (void)f.session.call(name, json::object()); }) == "stopped",
              std::string(name) + " not stopped");
        check(f.untouched(), "no input after stop");
    }
    for (const char* action : {"pause", "stop"}) {
        check(outcome([&] { (void)f.session.call("screensaver", {{"action", action}}); }) == "stopped",
              std::string("screensaver ") + action + " not stopped");
    }
    // Observation, screensaver status and resume still run (here they fail
    // on their own bad arguments, or as tools of another module).
    for (const char* name : {"windows_list", "displays_list", "display_capture", "ui_snapshot",
                             "ui_wait", "window_wait"}) {
        check(outcome([&] { (void)f.session.call(name, {{"bogus", 1}}); }) != "stopped",
              std::string(name) + " refused after stop");
    }
    for (const char* action : {"status", "resume"}) {
        check(outcome([&] { (void)f.session.call("screensaver", {{"action", action}, {"bogus", 1}}); }) !=
                  "stopped",
              std::string("screensaver ") + action + " refused after stop");
    }
    // A read-only tool's checks do not consult the latch.
    Fixture g;
    g.stop.trip();
    check(outcome([&] { (void)g.session.call("displays_list", json::object()); }) == "ok",
          "displays_list works after stop");
    check(g.untouched(), "no input after stop");
}

void readiness_queries_preserve_the_proof() {
    for (const char* name : {"cursor_position", "session_status", "run"}) {
        Fixture f;
        (void)outcome([&] { (void)f.session.call(name, json::object()); });
        check(f.session.capture.has_value(), std::string(name) + " consumed the proof");
        Fixture g;
        check(outcome([&] { (void)g.session.call(name, {{"extra", true}}); }) != "ok",
              std::string(name) + " accepted extra");
        check(g.session.capture.has_value(), "proof kept on failure");
    }
}

void display_proof_requires_matching_display_key() {
    const std::vector<json> cases{
        {{"display", "d1-1"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}},
        {{"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}},
        {{"display", "d1-0"}, {"target", "w1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}},
        // Matching key, but no display was listed in this session.
        {{"display", "d1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}},
    };
    for (const auto& args : cases) {
        Fixture f;
        f.session.capture->target.reset();
        f.session.capture->display = "d1-0";
        check(outcome([&] { (void)f.session.call("click_at", args); }) == "invalid_argument",
              "display proof mismatch is InvalidArgument: " + args.dump());
        check(!f.session.capture.has_value(), "proof consumed");
        check(f.untouched(), "no input sent");
    }
    Fixture f;
    f.session.capture->target.reset();
    f.session.capture->display = "d1-0";
    check(message_of([&] {
              (void)f.session.call("click_at", {{"display", "d1-0"}, {"capture_id", "c1"}, {"x", 1}, {"y", 1}});
          }) == "unknown/stale display; call displays_list again",
          "unlisted display is stale");
}

void unknown_tools_and_cancellation() {
    Fixture f;
    check(message_of([&] { (void)f.session.call("bogus_tool", json::object()); }) == "unknown tool",
          "unknown tool");
    check(!f.session.capture.has_value(), "unknown tool consumed the proof");
    Fixture g;
    const auto error = report_of([&] {
        (void)g.session.call("displays_list", json::object(), [] { throw parity::cancelled(); });
    });
    check(error.code == "cancelled" && error.retryable, "cancellation is typed and retryable");
    check(error.message == "request cancelled or client disconnected", "cancellation message");
    check(g.untouched(), "no input sent");
}

void argument_decode_errors_are_clean_invalid_arguments() {
    Fixture f;
    const auto e = report_of([&] { (void)f.session.call("displays_list", {{"bogus", 1}}); });
    check(e.code == "invalid_argument" && !e.retryable, "decode error code");
    check(e.message == "invalid tool arguments: unknown field `bogus`, there are no fields",
          "serde wording: " + e.message);
    check(e.message.find("input backend") == std::string::npos && e.message.find("io:") == std::string::npos,
          "no backend/io prefix");
    check(e.hint.find("inputSchema") != std::string::npos, "inputSchema hint");
    check(f.untouched(), "no input sent");
    // Serde type and value errors.
    const auto type = report_of([&] {
        (void)f.session.call("display_capture", {{"display", 5}});
    });
    check(type.message == "invalid tool arguments: invalid type: integer `5`, expected a string",
          "type error wording: " + type.message);
    const auto value = report_of([&] {
        (void)f.session.call("display_capture", {{"display", "d1-0"}, {"max_width", -1}});
    });
    check(value.message == "invalid tool arguments: invalid value: integer `-1`, expected u32",
          "value error wording: " + value.message);
    const auto missing = report_of([&] { (void)f.session.call("display_capture", json::object()); });
    check(missing.message == "invalid tool arguments: missing field `display`",
          "missing field wording: " + missing.message);
    const auto not_object = report_of([&] { (void)f.session.call("displays_list", json::array()); });
    check(not_object.message == "invalid tool arguments: invalid type: sequence, expected struct Empty",
          "non-object wording: " + not_object.message);
    const auto region = report_of([&] {
        (void)f.session.call("display_capture",
                             {{"display", "d1-0"}, {"region", {{"left", 0}, {"top", 0}, {"width", 1}}}});
    });
    check(region.message == "invalid tool arguments: missing field `height`",
          "nested missing field: " + region.message);
    // An error result carries the same facts.
    const auto result = [&] {
        try {
            (void)f.session.call("click_at", {{"target", "never"}, {"x", 1}, {"y", 1}, {"extra", 1}});
        } catch (...) {
            return parity::error_result(std::current_exception());
        }
        return json();
    }();
    check(result["isError"] == true && result["structuredContent"]["code"] == "invalid_argument",
          "error result shape");
}

void describe_adds_recovery_hints_per_variant() {
    struct Case {
        Error error;
        const char* hint;
    };
    const std::vector<Case> cases{
        {Error(ErrorCode::WindowNotFound, "window no longer exists"), "windows_list"},
        {Error(ErrorCode::PermissionDenied, "SetForegroundWindow"), "display_capture"},
        {Error(ErrorCode::PermissionDenied, "target window lost foreground focus"), "capture"},
        {Error(ErrorCode::PermissionDenied, "app_launch disabled; set AUTOGUI_ALLOW_LAUNCH=1"),
         "AUTOGUI_ALLOW_LAUNCH=1 to allow"},
        {Error(ErrorCode::PermissionDenied, "other"), "integrity"},
        {Error(ErrorCode::FailSafe, "fail-safe triggered at corner (0, 0)"), "corner"},
        {Error(ErrorCode::ImageNotFound, "image not found"), "scale"},
        {Error(ErrorCode::UnsupportedPlatform, "unsupported platform"), "Windows"},
        {Error(ErrorCode::FeatureDisabled, "opencv"), "feature"},
        {Error(ErrorCode::Input, "enigo"), "session_status"},
        {Error(ErrorCode::Screenshot, "dxgi"), "session_status"},
        {Error(ErrorCode::Io, "timed out waiting for window state"), "raise timeout"},
        {Error(ErrorCode::Stopped, "stopped by emergency stop chord (Ctrl+Alt+F12)"), "Ctrl+Alt+F12"},
        {Error(ErrorCode::ElementNotFound, "x"), "ui_snapshot"},
        {Error(ErrorCode::AmbiguousElement, "3 ui elements match; narrow the selector"), "automation_id"},
        {Error(ErrorCode::Clipboard, "busy"), "type_text"},
        {Error(ErrorCode::Uia, "unconfirmed: invoke"), "may already have taken effect"},
        {Error(ErrorCode::Uia, "COM"), "fall back"},
    };
    for (const auto& c : cases) {
        const auto text = parity::describe(std::make_exception_ptr(c.error));
        const auto message = parity::error_message(c.error);
        check(text.rfind(message, 0) == 0, "describe starts with the message: " + text);
        check(text.find("Hint: ") != std::string::npos, "describe has a hint: " + text);
        check(text.find(c.hint) != std::string::npos, "hint text: " + text);
    }
    check(parity::describe(std::make_exception_ptr(parity::cancelled())) ==
              "request cancelled or client disconnected. Hint: request was cancelled or the client "
              "disconnected; no further input was sent",
          "cancellation describe text");
    check(parity::describe(std::make_exception_ptr(
              Error(ErrorCode::InvalidArgument, "capture expired; capture again"))) ==
              "invalid argument: capture expired; capture again",
          "invalid argument has no hint");
    check(parity::describe(std::make_exception_ptr(Error(ErrorCode::Io, "disk"))) == "io: disk",
          "plain io has no hint");
    // Rust Display texts.
    check(parity::error_message(Error(ErrorCode::FailSafe, "fail-safe triggered at corner (0, 0)")) ==
              "fail-safe triggered at corner Point { x: 0, y: 0 }",
          "fail-safe Debug point");
    check(parity::error_message(Error(ErrorCode::WindowNotFound, "window no longer exists")) ==
              "window not found",
          "window not found text");
    check(parity::error_message(Error(ErrorCode::Stopped, "stopped by emergency stop chord (Ctrl+Alt+F12)")) ==
              "stopped by the emergency stop chord (Ctrl+Alt+F12)",
          "stopped text");
    check(parity::error_message(Error(ErrorCode::InvalidArgument, "invalid argument: x")) ==
              "invalid argument: x",
          "prefix not doubled");
}

void errors_carry_stable_codes_and_retryability() {
    struct Case {
        std::exception_ptr error;
        const char* code;
        bool retryable;
    };
    const auto ptr = [](auto e) { return std::make_exception_ptr(e); };
    const std::vector<Case> cases{
        {ptr(Error(ErrorCode::WindowNotFound, "gone")), "window_not_found", false},
        {ptr(Error(ErrorCode::ImageNotFound, "")), "image_not_found", true},
        {ptr(Error(ErrorCode::FailSafe, "fail-safe triggered at corner (0, 0)")), "fail_safe", true},
        {ptr(Error(ErrorCode::PermissionDenied, "SetForegroundWindow")), "permission_denied", true},
        {ptr(Error(ErrorCode::PermissionDenied, "app_launch disabled; set AUTOGUI_ALLOW_LAUNCH=1")),
         "permission_denied", false},
        {ptr(Error(ErrorCode::InvalidArgument, "x required")), "invalid_argument", false},
        {ptr(Error(ErrorCode::InvalidArgument, "window moved during capture; retry")),
         "invalid_argument", true},
        {ptr(std::invalid_argument("invalid tool arguments: unknown field")), "invalid_argument", false},
        {ptr(Error(ErrorCode::Input, "enigo")), "input_failed", true},
        {ptr(Error(ErrorCode::Screenshot, "dxgi")), "capture_failed", true},
        {ptr(Error(ErrorCode::UnsupportedPlatform, "")), "unsupported", false},
        {ptr(Error(ErrorCode::FeatureDisabled, "opencv")), "unsupported", false},
        {ptr(Error(ErrorCode::Io, "timed out: late")), "timeout", true},
        {ptr(parity::cancelled()), "cancelled", true},
        // Wording alone never means cancellation.
        {ptr(Error(ErrorCode::Input, "request cancelled or client disconnected")), "input_failed", true},
        {ptr(Error(ErrorCode::Io, "file not found: gone")), "not_found", false},
        {ptr(Error(ErrorCode::Io, "disk")), "internal", false},
        {ptr(Error(ErrorCode::Stopped, "")), "stopped", false},
        {ptr(Error(ErrorCode::ElementNotFound, "")), "element_not_found", false},
        {ptr(Error(ErrorCode::AmbiguousElement, "2 ui elements match; narrow the selector")),
         "ambiguous_element", false},
        {ptr(Error(ErrorCode::Clipboard, "busy")), "input_failed", true},
        {ptr(Error(ErrorCode::Uia, "unconfirmed: x")), "internal", false},
        {ptr(std::runtime_error("boom")), "internal", false},
    };
    for (const auto& c : cases) {
        const auto r = parity::error_result(c.error);
        const auto& s = r["structuredContent"];
        check(r["isError"] == true, "isError");
        check(s["code"] == c.code, std::string("code ") + c.code + " got " + s["code"].dump());
        check(s["retryable"] == c.retryable, std::string("retryable for ") + c.code);
        check(r["content"][0]["text"] == parity::describe(c.error), "text is describe()");
        const auto report = parity::report(c.error);
        check(s["hint"].is_string() == !report.hint.empty(), "hint null iff empty");
        check(s["message"] == report.message, "message");
    }
    check(parity::report(ptr(parity::cancelled())).message == "request cancelled or client disconnected",
          "cancelled message has no io prefix");
    check(parity::report(ptr(std::invalid_argument("unknown field `x`"))).message ==
              "invalid tool arguments: unknown field `x`",
          "decode marker prefix added");
}

// ---------------------------------------------------------------- session state

void targets_displays_and_capture_ids() {
    Fixture f;
    check(f.session.next_capture_id() == "c1" && f.session.next_capture_id() == "c2", "capture ids");
    check(message_of([&] { (void)f.session.target("w1-0"); }) ==
              "unknown/stale target; call windows_list again",
          "unlisted target");
    // Window registration (read-only enumeration). A vanished window is
    // skipped but keeps its index.
    auto windows = autogui::Window::all_windows();
    std::vector<autogui::Window> listed{autogui::Window(0x7ffff0, 1, 1)};
    if (!windows.empty()) {
        listed.push_back(windows.front());
    }
    const auto details = f.session.register_windows(listed, [] {});
    check(details.size() == listed.size() - 1, "vanished window skipped");
    if (!details.empty()) {
        const auto& d = details.front();
        check(d["target"] == "w1-1", "index kept after a skipped window");
        check(d.contains("pid") && d.contains("process") && d.contains("class"), "process fields");
        check(d["process"].is_null() ||
                  d["process"].get<std::string>().find_first_of("\\/") == std::string::npos,
              "process is a base name");
        check(outcome([&] { (void)f.session.target("w1-1"); }) == "ok", "listed target resolves");
        (void)f.session.register_windows({}, [] {});
        check(outcome([&] { (void)f.session.target("w1-1"); }) == "invalid_argument",
              "re-list invalidates old targets");
    }
    check(outcome([&] {
              (void)f.session.register_windows(std::vector<autogui::Window>(513, autogui::Window(1, 1, 1)),
                                               [] {});
          }) == "invalid_argument",
          "over 512 windows rejected");
    // Display registration.
    const auto first = f.session.call("displays_list", json::object());
    check(first.data["displays"].is_array() && !first.data["displays"].empty(), "displays listed");
    check(first.data["displays"][0]["display"] == "d1-0", "display key");
    check(first.data["displays"][0]["coordinates"] == "windows desktop physical pixels",
          "display coordinates");
    check(first.data["note"].get<std::string>().find("IDD virtual") != std::string::npos, "note");
    check(outcome([&] { (void)f.session.display("d1-0"); }) == "ok", "listed display resolves");
    (void)f.session.call("displays_list", json::object());
    check(message_of([&] { (void)f.session.display("d1-0"); }) ==
              "unknown/stale display; call displays_list again",
          "re-list invalidates old displays");
    check(outcome([&] { (void)f.session.display("d2-0"); }) == "ok", "new generation resolves");
    // Module state slots.
    auto& counter = f.session.modules().get<int>("counter");
    counter = 41;
    check(++f.session.modules().get<int>("counter") == 42, "module slot persists");
    check(outcome([&] { (void)f.session.modules().get<double>("counter"); }) == "other",
          "slot type is checked");
}

void definitions_match_handles() {
    const auto& defs = Session::definitions();
    check(defs.is_array() && defs.size() == 27, "27 rsautogui definitions");
    std::set<std::string> names;
    for (const auto& d : defs) {
        names.insert(d.at("name").get<std::string>());
        check(Session::handles(d.at("name").get<std::string>()), "definition is handled");
    }
    check(names.size() == 27, "unique names");
    check(Session::handles("click_at") && Session::handles("run") && !Session::handles("screen_size"),
          "every rsautogui tool is claimed, the screen_size extension is not");
    check(&Session::definitions() == &defs, "parsed once");
}

// Read-only end-to-end display_capture on the primary display with the real
// SDK backend; pointer use stops at verification, before any input.
void display_capture_end_to_end() {
    autogui::AutoGui gui;
    gui.settings_mut().pause = milliseconds{0};
    autogui::stop::StopLatch stop;
    Session session(gui, stop);
    const auto listed = session.call("displays_list", json::object());
    std::string key;
    Rect bounds{};
    for (const auto& d : listed.data["displays"]) {
        if (d["primary"] == true) {
            key = d["display"].get<std::string>();
            bounds = Rect{d["rect"]["left"].get<int>(), d["rect"]["top"].get<int>(),
                          d["rect"]["width"].get<int>(), d["rect"]["height"].get<int>()};
        }
    }
    check(!key.empty(), "primary display listed");
    const Rect region{bounds.left + 8, bounds.top + 8, 320, 200};
    const auto result = session.call(
        "display_capture", {{"display", key}, {"region", parity::rect_json(region)}, {"max_width", 256}});
    const auto& m = result.data;
    check(m["display"] == key && m["capture_id"] == "c1", "display/capture_id");
    check(m["region"] == parity::rect_json(region), "region echoed");
    check(m["image"] == json{{"width", 256}, {"height", 160}}, "downscaled image size");
    check(m["scale"] == json(0.8), "scale 0.8");
    check(m["single_use"] == true && m["expires_in_seconds"] == 60, "proof metadata");
    check(m["coordinates"] == "windows desktop physical pixels", "coordinates");
    check(m["pointer_coordinates"].get<std::string>().find("use with display (not target)") !=
              std::string::npos,
          "pointer_coordinates");
    check(m.contains("device_name"), "device_name");
    check(result.png_base64.has_value(), "PNG attached");
    const auto png = decode_png(result.png_base64.value_or(""));
    check(png && png->width() == 256 && png->height() == 160, "PNG decodes to the image size");
    check(session.capture && session.capture->display == key && !session.capture->target &&
              session.capture->bounds == region && session.capture->region == region &&
              session.capture->image == autogui::Size{256, 160} &&
              session.capture->frame.width() == 320,
          "display proof stored with the full-resolution frame");
    // Pre-input verification is read-only: patch and topology checks pass
    // against a fresh capture (retry: the desktop may repaint).
    bool verified = false;
    for (int attempt = 0; attempt < 5 && !verified; ++attempt) {
        const auto again = session.call("display_capture",
                                        {{"display", key}, {"region", parity::rect_json(region)}});
        const auto display = session.display(key);
        const auto point = session.capture->point(std::nullopt, key, session.capture->id, 5, 5, session.now());
        verified = outcome([&] {
                       parity::proof_verify(*session.capture, session, nullptr, &display, point, [] {});
                   }) == "ok";
        check(again.data["image"] == json{{"width", 320}, {"height", 200}}, "unscaled capture");
    }
    check(verified, "display proof verifies against the live desktop");
    // The id advanced; a wrong coordinate consumes the proof without input.
    const auto id = session.capture->id;
    check(outcome([&] {
              (void)session.call("click_at", {{"display", key}, {"capture_id", id}, {"x", 320}, {"y", 0}});
          }) == "invalid_argument",
          "point outside the image rejected");
    check(!session.capture.has_value(), "proof consumed");
    // Regions outside the display and bad sizes are rejected.
    const Rect outside{bounds.left + bounds.width - 10, bounds.top, 20, 20};
    check(message_of([&] {
              (void)session.call("display_capture", {{"display", key}, {"region", parity::rect_json(outside)}});
          }) == "capture region must fit inside the selected display",
          "region must fit inside the display");
    check(message_of([&] {
              (void)session.call("display_capture",
                                 {{"display", key}, {"region", {{"left", 0}, {"top", 0}, {"width", 0}, {"height", 5}}}});
          }) == "capture region must be positive and at most 16 megapixels",
          "empty region rejected");
    check(message_of([&] {
              (void)session.call("display_capture", {{"display", key}, {"max_width", 100}});
          }) == "max_width must be 256..16384",
          "max_width range");
    check(message_of([&] { (void)session.call("display_capture", {{"display", "d9-0"}}); }) ==
              "unknown/stale display; call displays_list again",
          "stale display key");
}

} // namespace

int main() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    path_durations_split_by_length_and_fall_back_to_equal();
    capture_binding_expiry_and_half_open_coordinates();
    downscaled_proof_maps_image_pixels_into_the_region();
    display_proof_binds_display_and_rejects_target_mixups();
    drag_endpoints_map_through_the_same_proof();
    button_names();
    nonempty_edge_patches_and_changed_pixels();
    sliced_sleep_polls_every_slice_and_stops_on_error();
    unicode_batches_and_stop_on_cancel_or_focus_error();
    drag_path_event_order_and_limits();
    drag_path_releases_button_after_stop();
    drag_path_releases_button_when_failsafe_trips_mid_path();
    png_result_is_lossless();
    max_width_downscales_only_wider_frames_and_rejects_bad_values();
    negative_bounds_include_first_pixel_and_exclude_end();
    nested_dpi_scopes_restore_the_callers_context();
    real_displays_enumerate_validate_and_capture();
    invalid_pointer_attempts_consume_latest_capture_without_input();
    other_tool_calls_invalidate_capture_even_if_arguments_fail();
    drag_path_and_paste_reject_bad_arguments_without_input();
    stop_latch_refuses_input_tools_but_not_observation();
    readiness_queries_preserve_the_proof();
    display_proof_requires_matching_display_key();
    unknown_tools_and_cancellation();
    argument_decode_errors_are_clean_invalid_arguments();
    describe_adds_recovery_hints_per_variant();
    errors_carry_stable_codes_and_retryability();
    targets_displays_and_capture_ids();
    definitions_match_handles();
    display_capture_end_to_end();
    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
    std::printf("core_test: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
