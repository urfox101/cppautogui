// Tests for the locate / click_image / paste_text parity tools and their
// helpers. Ports the Rust unit tests of rsautogui src/locate.rs,
// locate/confidence.rs (observable results), tests/locate_synthetic.rs,
// mcp/paste.rs and the clipboard helpers. Nothing here moves the mouse,
// presses a key, changes focus or touches the real clipboard.

#include "image_file.hpp"
#include "locate_test_stubs.hpp"
#include "locate_tools.hpp"
#include "paste_tools.hpp"
#include "session.hpp"

#include <autogui/backend.hpp>
#include <autogui/clipboard.hpp>
#include <autogui/gui.hpp>
#include <autogui/locate.hpp>
#include <autogui/stop.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace cppautogui::native::parity;
using autogui::Error;
using autogui::ErrorCode;
using autogui::Point;
using autogui::Rect;
using autogui::Rgb;
using autogui::Screenshot;

int g_failures = 0;
int g_checks = 0;

void check_impl(bool ok, const char* expression, const char* file, int line) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::cerr << "FAIL " << file << ":" << line << ": " << expression << "\n";
    }
}
#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __FILE__, __LINE__)

// Runs `fn` and returns the code and message of the autogui::Error it throws.
struct Thrown {
    bool threw{false};
    ErrorCode code{ErrorCode::Io};
    std::string message;
};
template <typename Fn> Thrown catch_error(Fn&& fn) {
    try {
        fn();
    } catch (const Error& e) {
        return {true, e.code(), e.what()};
    }
    return {};
}
#define CHECK_THROWS(expr, expected_code, expected_message)                                      \
    do {                                                                                         \
        const Thrown thrown_ = catch_error([&] { (void)(expr); });                               \
        check_impl(thrown_.threw && thrown_.code == (expected_code) &&                           \
                       thrown_.message == (expected_message),                                    \
                   #expr " throws " #expected_code, __FILE__, __LINE__);                         \
        if (thrown_.threw && thrown_.message != (expected_message)) {                            \
            std::cerr << "   got: " << thrown_.message << "\n";                                  \
        }                                                                                        \
    } while (false)
#define CHECK_THROWS_CODE(expr, expected_code)                                                   \
    do {                                                                                         \
        const Thrown thrown_ = catch_error([&] { (void)(expr); });                               \
        check_impl(thrown_.threw && thrown_.code == (expected_code), #expr " throws " #expected_code, \
                   __FILE__, __LINE__);                                                          \
        if (thrown_.threw && thrown_.code != (expected_code)) {                                  \
            std::cerr << "   got: " << thrown_.message << "\n";                                  \
        }                                                                                        \
    } while (false)

const LocateCheck no_check{};

// ---------------------------------------------------------------------------
// Synthetic scenes shared with the Rust oracle (locate-oracle/src/main.rs).

Screenshot noise(std::uint32_t width, std::uint32_t height, std::uint32_t seed,
                 std::uint32_t levels) {
    std::uint32_t state = seed;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3);
    for (auto& p : pixels) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        p = static_cast<std::uint8_t>((state >> 8) % levels * (255 / std::max<std::uint32_t>(levels, 2)));
    }
    return Screenshot(width, height, std::move(pixels));
}

void plant(Screenshot& hay, const Screenshot& needle, int left, int top) {
    for (int y = 0; y < static_cast<int>(needle.height()); ++y) {
        for (int x = 0; x < static_cast<int>(needle.width()); ++x) {
            hay.set_pixel(left + x, top + y, needle.get_pixel(x, y));
        }
    }
}

Screenshot scene(std::uint32_t width, std::uint32_t height, const Screenshot& needle, bool gray_ui) {
    Screenshot hay = gray_ui ? Screenshot::solid(width, height, Rgb{236, 236, 236})
                             : noise(width, height, 99, 255);
    const int nw = static_cast<int>(needle.width());
    const int nh = static_cast<int>(needle.height());
    for (int y = 0; y < nh; ++y) {
        for (int x = 0; x < nw; ++x) {
            const Rgb color = needle.get_pixel(x, y);
            hay.set_pixel(x + 7, y + 5, color);
            const int plus = (x * 7 + y) % 9;
            const int minus = (x + y * 3) % 5;
            const Rgb noisy{static_cast<std::uint8_t>(std::min(color.r + plus, 255)), color.g,
                            static_cast<std::uint8_t>(std::max(color.b - minus, 0))};
            hay.set_pixel(static_cast<int>(width) - nw - 3 + x, static_cast<int>(height) - nh - 2 + y,
                          noisy);
        }
    }
    return hay;
}

std::uint64_t fnv(const std::string& text) {
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (const unsigned char c : text) {
        h ^= c;
        h *= 0x100000001b3ULL;
    }
    return h;
}

std::uint64_t fnv_bytes(const std::vector<std::uint8_t>& data) {
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (const std::uint8_t c : data) {
        h ^= c;
        h *= 0x100000001b3ULL;
    }
    return h;
}

std::string hits_text(const std::vector<Rect>& hits) {
    std::string text;
    for (std::size_t i = 0; i < hits.size(); ++i) {
        if (i != 0) {
            text += ';';
        }
        text += std::to_string(hits[i].left) + "," + std::to_string(hits[i].top) + "," +
                std::to_string(hits[i].width) + "," + std::to_string(hits[i].height);
    }
    return text;
}

Screenshot blocks(std::initializer_list<std::pair<int, int>> where) {
    Screenshot s = Screenshot::solid(200, 200, Rgb{255, 0, 0});
    for (const auto& [bx, by] : where) {
        for (int y = by; y < by + 10; ++y) {
            for (int x = bx; x < bx + 10; ++x) {
                s.set_pixel(x, y, Rgb{0, 0, 255});
            }
        }
    }
    return s;
}

const Screenshot blue10 = Screenshot::solid(10, 10, Rgb{0, 0, 255});

// ---------------------------------------------------------------------------
// locate.rs and tests/locate_synthetic.rs

void test_exact_basics() {
    // finds_block / locate_finds_blue_block
    const auto hits = locate_matches(blocks({{37, 61}}), blue10, std::nullopt, no_check);
    CHECK(hits.size() == 1);
    CHECK(hits.front() == (Rect{37, 61, 10, 10}));
    CHECK(autogui::center(hits.front()) == (Point{42, 66}));
    // missing / locate_missing_is_image_not_found: no hits (the tool raises).
    CHECK(locate_matches(blocks({}), blue10, std::nullopt, no_check).empty());
    // locate_all_two_separate_blocks
    const auto two = locate_matches(blocks({{10, 10}, {120, 150}}), blue10, std::nullopt, no_check);
    CHECK(two.size() == 2);
    CHECK(std::ranges::find(two, Rect{10, 10, 10, 10}) != two.end());
    CHECK(std::ranges::find(two, Rect{120, 150, 10, 10}) != two.end());
    // two_blocks (4x4 of colour 9)
    Screenshot hay = Screenshot::solid(80, 40, Rgb{0, 0, 0});
    for (int y = 2; y < 6; ++y) {
        for (int x = 2; x < 6; ++x) {
            hay.set_pixel(x, y, Rgb{9, 9, 9});
        }
        for (int x = 40; x < 44; ++x) {
            hay.set_pixel(x, y, Rgb{9, 9, 9});
        }
    }
    CHECK(locate_matches(hay, Screenshot::solid(4, 4, Rgb{9, 9, 9}), std::nullopt, no_check).size() == 2);
    // missing with a different needle
    CHECK(locate_matches(Screenshot::solid(20, 20, Rgb{0, 0, 0}), Screenshot::solid(3, 3, Rgb{1, 2, 3}),
                         std::nullopt, no_check)
              .empty());
}

void test_needle_larger_and_invalid_images() {
    // needle_larger_than_haystack_is_invalid_argument
    CHECK_THROWS(locate_matches(blocks({}), Screenshot::solid(300, 300, Rgb{0, 0, 255}), std::nullopt,
                                no_check),
                 ErrorCode::InvalidArgument, "needle larger than search region");
    CHECK_THROWS(locate_matches(blocks({}), Screenshot::solid(300, 3, Rgb{0, 0, 255}), 0.9F, no_check),
                 ErrorCode::InvalidArgument, "needle larger than search region");
    // invalid_pixels_and_empty_images_are_rejected
    CHECK_THROWS_CODE(Screenshot(3, 2, std::vector<std::uint8_t>(2)), ErrorCode::InvalidArgument);
    CHECK_THROWS(locate_matches(Screenshot::solid(8, 8, Rgb{0, 0, 0}), Screenshot{}, std::nullopt, no_check),
                 ErrorCode::InvalidArgument, "image dimensions must be positive");
    CHECK_THROWS(locate_matches(Screenshot{}, Screenshot::solid(2, 2, Rgb{0, 0, 0}), 0.9F, no_check),
                 ErrorCode::InvalidArgument, "image dimensions must be positive");
    // confidence range
    CHECK_THROWS(locate_matches(blocks({}), blue10, 1.5F, no_check), ErrorCode::InvalidArgument,
                 "confidence must be 0.0..=1.0");
    CHECK_THROWS(locate_matches(blocks({}), blue10, -0.1F, no_check), ErrorCode::InvalidArgument,
                 "confidence must be 0.0..=1.0");
}

void test_search_can_be_interrupted() {
    const Screenshot hay = Screenshot::solid(40, 40, Rgb{0, 0, 0});
    const Screenshot needle = Screenshot::solid(2, 2, Rgb{255, 0, 0});
    int checks = 0;
    const Thrown thrown = catch_error([&] {
        (void)locate_matches(hay, needle, std::nullopt, [&] {
            if (++checks == 3) {
                throw Error(ErrorCode::FailSafe, "fail-safe");
            }
        });
    });
    CHECK(thrown.threw && thrown.code == ErrorCode::FailSafe);
    CHECK(checks == 3);
    // The confidence path also honours the callback.
    int calls = 0;
    const Thrown direct = catch_error([&] {
        (void)locate_matches(scene(210, 150, noise(20, 12, 7, 255), false), noise(20, 12, 7, 255), 0.9F,
                             [&] {
                                 if (++calls == 4) {
                                     throw Error(ErrorCode::FailSafe, "fail-safe");
                                 }
                             });
    });
    CHECK(direct.threw && direct.code == ErrorCode::FailSafe);
    CHECK(calls == 4);
}

void test_confidence_regressions() {
    // regression_grayscale_bright_pixels (SDK grayscale exact, and the direct scorer)
    Screenshot hay = Screenshot::solid(6, 5, Rgb{255, 255, 255});
    const Screenshot needle = Screenshot::solid(2, 2, Rgb{180, 240, 160});
    for (int y = 1; y < 3; ++y) {
        for (int x = 3; x < 5; ++x) {
            hay.set_pixel(x, y, Rgb{180, 240, 160});
        }
    }
    autogui::LocateOptions gray;
    gray.grayscale = true;
    const auto sdk = autogui::locate_all_in(hay, needle, gray);
    CHECK(sdk.size() == 1 && sdk.front() == (Rect{3, 1, 2, 2}));
    const auto direct = locate_matches_reference(hay, needle, true, 1.0F, no_check);
    CHECK(direct.size() == 1 && direct.front() == (Rect{3, 1, 2, 2}));

    // regression_flat_template_rejects_different_color (the SDK matcher accepts
    // this; locate_matches must not).
    CHECK(locate_matches(Screenshot::solid(3, 3, Rgb{200, 0, 0}), Screenshot::solid(3, 3, Rgb{255, 0, 0}),
                         0.95F, no_check)
              .empty());
    // regression_flat_template_tolerates_small_pixel_noise (grayscale, 0.99)
    Screenshot flat = Screenshot::solid(3, 3, Rgb{100, 100, 100});
    Screenshot noisy = flat;
    noisy.set_pixel(1, 1, Rgb{101, 101, 101});
    const auto tolerant = locate_matches_reference(noisy, flat, true, 0.99F, no_check);
    CHECK(tolerant.size() == 1 && tolerant.front() == (Rect{0, 0, 3, 3}));
    // The same through the colour path at 0.99 (error 1/sqrt(27)/255 well under 1%).
    CHECK(locate_matches(noisy, flat, 0.99F, no_check).size() == 1);

    // confidence_finds_a_near_match
    Screenshot near = Screenshot::solid(12, 10, Rgb{8, 8, 8});
    Screenshot target = Screenshot::solid(4, 4, Rgb{0, 0, 0});
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const Rgb color = (x + y) % 2 == 0 ? Rgb{240, 20, 10} : Rgb{10, 30, 230};
            target.set_pixel(x, y, color);
            near.set_pixel(x + 5, y + 3, color);
        }
    }
    near.set_pixel(8, 4, Rgb{215, 35, 25});
    const auto found = locate_matches(near, target, 0.9F, no_check);
    CHECK(found.size() == 1 && found.front() == (Rect{5, 3, 4, 4}));
}

void test_fft_order_region_and_low_contrast() {
    Screenshot hay = Screenshot::solid(150, 110, Rgb{15, 30, 60});
    Screenshot needle = Screenshot::solid(18, 14, Rgb{0, 0, 0});
    for (int y = 0; y < 14; ++y) {
        for (int x = 0; x < 18; ++x) {
            const Rgb color{static_cast<std::uint8_t>((x * 73 + y * 29) % 220),
                            static_cast<std::uint8_t>((x * 31 + y * 91) % 220),
                            static_cast<std::uint8_t>((x * 47 + y * 13) % 220)};
            needle.set_pixel(x, y, color);
            hay.set_pixel(x + 110, y + 80, color);
            const int delta = (x + y) % 2 == 0 ? 15 : 0;
            hay.set_pixel(x + 20, y + 20,
                          Rgb{static_cast<std::uint8_t>(color.r + delta), color.g, color.b});
        }
    }
    // fft_confidence_preserves_region_and_best_match_order: the SDK handles
    // regions (the MCP tools never pass one).
    autogui::LocateOptions options;
    options.confidence = 0.97;
    options.region = Rect{10, 10, 130, 95};
    const auto hits = autogui::locate_all_in(hay, needle, options);
    CHECK(hits.size() == 2);
    if (hits.size() == 2) {
        CHECK(hits[0] == (Rect{110, 80, 18, 14}));
        CHECK(hits[1] == (Rect{20, 20, 18, 14}));
    }
    // The same ranking through locate_matches on the cropped haystack.
    const auto cropped = locate_matches(hay.region(Rect{10, 10, 130, 95}), needle, 0.97F, no_check);
    CHECK(cropped.size() == 2);
    if (cropped.size() == 2) {
        CHECK(cropped[0] == (Rect{100, 70, 18, 14}));
        CHECK(cropped[1] == (Rect{10, 10, 18, 14}));
    }
    options.confidence = 1.0;
    const auto best = autogui::locate_in(hay, needle, options);
    CHECK(best && *best == (Rect{110, 80, 18, 14}));

    // fft_low_contrast_template_keeps_a_perfect_match (grayscale)
    Screenshot white = Screenshot::solid(150, 100, Rgb{255, 255, 255});
    Screenshot template_ = Screenshot::solid(64, 32, Rgb{255, 255, 255});
    template_.set_pixel(21, 11, Rgb{254, 254, 254});
    white.set_pixel(81, 51, Rgb{254, 254, 254});
    autogui::LocateOptions low;
    low.confidence = 1.0;
    low.grayscale = true;
    const auto perfect = autogui::locate_in(white, template_, low);
    CHECK(perfect && *perfect == (Rect{60, 40, 64, 32}));
    const auto colour = locate_matches(white, template_, 1.0F, no_check);
    CHECK(colour.size() == 1 && colour.front() == (Rect{60, 40, 64, 32}));
}

// The tiled FFT path against the direct scorer where tiles meet (tile step 237).
void test_tiled_fft_matches_direct_scorer() {
    const Screenshot needle = noise(20, 12, 17, 255);
    Screenshot hay = noise(400, 130, 23, 255);
    for (const auto& [x, y] : std::vector<std::pair<int, int>>{{0, 0}, {236, 10}, {237, 50}, {230, 118}, {380, 118}}) {
        plant(hay, needle, x, y);
    }
    // A second hay with a noisy near-copy straddling the boundary too.
    Screenshot noisy_hay = hay;
    for (int y = 0; y < 12; ++y) {
        for (int x = 0; x < 20; ++x) {
            const Rgb c = needle.get_pixel(x, y);
            noisy_hay.set_pixel(120 + x, 70 + y, Rgb{static_cast<std::uint8_t>(std::min(c.r + (x + y) % 7, 255)), c.g, c.b});
        }
    }
    for (const Screenshot* scene_ : {&hay, &noisy_hay}) {
        for (const float threshold : {0.5F, 0.9F, 0.99F, 1.0F}) {
            const auto fft = locate_matches(*scene_, needle, threshold, no_check);
            const auto direct = locate_matches_reference(*scene_, needle, false, threshold, no_check);
            check_impl(fft == direct, ("tiled FFT == direct scorer at " + std::to_string(threshold)).c_str(),
                       __FILE__, __LINE__);
            if (threshold == 1.0F) {
                check_impl(fft.size() == 5, "all planted copies found across tile boundaries", __FILE__, __LINE__);
            }
        }
    }
}

void test_suppress_overlap() {
    // Many overlapping hits: 3x2 needle over a solid field keeps a grid of
    // non-overlapping tiles (IoU 0.3 rule), in raster order.
    const Screenshot hay = Screenshot::solid(30, 20, Rgb{4, 5, 6});
    const auto hits = locate_matches(hay, Screenshot::solid(3, 2, Rgb{4, 5, 6}), std::nullopt, no_check);
    // 1 px column overlap has IoU 0.2 and survives; 2 px has 0.5 and does not.
    CHECK(hits.front() == (Rect{0, 0, 3, 2}));
    CHECK(hits[1] == (Rect{2, 0, 3, 2}));
    CHECK(hits.size() > 100); // dense interleaved tiling (exact count verified by the oracle cases)
    // 1x1 hits skip suppression and keep everything.
    std::vector<Rect> ones{{0, 0, 1, 1}, {0, 0, 1, 1}, {1, 0, 1, 1}};
    CHECK(suppress_overlap(ones, no_check).size() == 3);
    // Negative coordinates use floor division for the grid cell.
    const std::vector<Rect> negative{{-5, -5, 4, 4}, {-4, -4, 4, 4}, {10, 10, 4, 4}};
    CHECK(suppress_overlap(negative, no_check).size() == 2);
}

struct OracleEntry {
    const char* key;
    std::uint64_t hash;
};
const std::vector<OracleEntry>& oracle_cases() {
    static const std::vector<OracleEntry> cases{
#include "locate_oracle_cases.inc"
    };
    return cases;
}

std::string conf_label(std::optional<float> c) {
    if (!c) {
        return "None";
    }
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%g", static_cast<double>(*c));
    std::string text = buffer;
    if (text == "1") {
        text = "1.0";
    }
    return "Some(" + text + ")";
}

// Compares every case against hashes of the Rust (rsautogui 3e52013) output.
void test_matches_rust_oracle() {
    std::map<std::string, std::uint64_t> expected;
    for (const auto& entry : oracle_cases()) {
        expected[entry.key] = entry.hash;
    }
    const Screenshot needle = noise(20, 12, 7, 255);
    Screenshot flat = Screenshot::solid(16, 9, Rgb{120, 130, 140});
    flat.set_pixel(3, 3, Rgb{121, 130, 140});
    const Screenshot constant = Screenshot::solid(18, 10, Rgb{236, 236, 236});
    const Screenshot red = Screenshot::solid(3, 3, Rgb{255, 0, 0});
    struct Case {
        std::string name;
        Screenshot hay;
        Screenshot needle;
    };
    const std::vector<Case> cases{
        {"noise210", scene(210, 150, needle, false), needle},
        {"ui333", scene(333, 177, needle, true), needle},
        {"flat150", scene(150, 120, flat, true), flat},
        {"const160", scene(160, 110, constant, true), constant},
        {"odd180", scene(180, 60, needle, false), needle},
        {"odd401", scene(401, 97, needle, false), needle},
        {"flatdiff", Screenshot::solid(3, 3, Rgb{200, 0, 0}), red},
        {"flatnear", Screenshot::solid(3, 3, Rgb{250, 0, 0}), red},
        {"flatsolid260", Screenshot::solid(260, 300, Rgb{4, 5, 6}), Screenshot::solid(3, 2, Rgb{4, 5, 6})},
    };
    const std::array<std::optional<float>, 6> confidences{std::nullopt, 0.5F, 0.8F, 0.95F, 0.999F, 1.0F};
    int compared = 0;
    int sdk_disagreements = 0;
    for (const Case& c : cases) {
        for (const bool gray : {false, true}) {
            for (const auto conf : confidences) {
                const std::string key = c.name + "|" + conf_label(conf) + "|" + (gray ? "true" : "false");
                const auto it = expected.find(key);
                if (it == expected.end()) {
                    continue;
                }
                ++compared;
                std::vector<Rect> actual;
                if (!gray) {
                    actual = locate_matches(c.hay, c.needle, conf, no_check);
                } else {
                    // The MCP tools never use grayscale; the direct scorer and the
                    // SDK matcher are still compared with the Rust result.
                    if (!conf) {
                        actual = locate_exact(c.hay, c.needle, true, no_check);
                    } else {
                        actual = locate_matches_reference(c.hay, c.needle, true, *conf, no_check);
                    }
                }
                if (fnv(hits_text(actual)) != it->second) {
                    ++g_failures;
                    std::cerr << "FAIL oracle mismatch " << key << " got " << hits_text(actual).substr(0, 120)
                              << "\n";
                }
                ++g_checks;
                if (conf && !gray) {
                    // The direct scorer must agree for every case.
                    const auto direct = locate_matches_reference(c.hay, c.needle, false, *conf, no_check);
                    check_impl(fnv(hits_text(direct)) == it->second, ("direct scorer " + key).c_str(),
                               __FILE__, __LINE__);
                    // Informational: SDK matcher against the oracle.
                    autogui::LocateOptions opt;
                    opt.confidence = static_cast<double>(*conf);
                    if (*conf > 0.0F) {
                        const auto sdk_hits = autogui::locate_all_in(c.hay, c.needle, opt);
                        if (fnv(hits_text(sdk_hits)) != it->second) {
                            ++sdk_disagreements;
                            std::cout << "note: SDK matcher differs from rsautogui for " << key << "\n";
                        }
                    }
                }
                if (gray && conf) {
                    autogui::LocateOptions opt;
                    opt.confidence = static_cast<double>(*conf);
                    opt.grayscale = true;
                    const auto sdk_hits = autogui::locate_all_in(c.hay, c.needle, opt);
                    if (fnv(hits_text(sdk_hits)) != it->second) {
                        ++sdk_disagreements;
                        std::cout << "note: SDK grayscale matcher differs from rsautogui for " << key
                                  << "\n";
                    }
                }
            }
        }
    }
    // busy scene: exact hits, 1x1 needle, and confidence with planted copies
    const Screenshot busy_needle = noise(9, 6, 5, 4);
    Screenshot busy = noise(640, 400, 11, 4);
    for (const auto& [l, t] : std::vector<std::pair<int, int>>{{0, 0}, {631, 394}, {100, 40}, {104, 42}, {230, 199}}) {
        plant(busy, busy_needle, l, t);
    }
    const auto busy_exact = locate_matches(busy, busy_needle, std::nullopt, no_check);
    CHECK(fnv(hits_text(busy_exact)) == expected["busy|None|false"]);
    CHECK(fnv(hits_text(locate_matches(busy, noise(1, 1, 3, 4), std::nullopt, no_check))) ==
          expected["busy1x1|None|false"]);
    CHECK(fnv(hits_text(locate_matches(busy, busy_needle, 0.9F, no_check))) == expected["busyc|Some(0.9)|false"]);
    CHECK(compared >= 100);
    std::cout << "oracle cases compared: " << compared << ", SDK matcher disagreements (informational): "
              << sdk_disagreements << "\n";
}

// ---------------------------------------------------------------------------
// locate_target with a scripted desktop

struct FakeDesktop {
    Rect window{100, 100, 400, 300};
    Rect region{100, 100, 400, 300};
    bool active{true};
    int captures{0};
    std::chrono::steady_clock::time_point clock{};
    std::vector<std::chrono::nanoseconds> sleeps;
    std::function<Screenshot(int)> frame;
    std::function<void(FakeDesktop&)> on_capture;

    TargetProbe probe() {
        TargetProbe p;
        p.require_active = [this] {
            if (!active) {
                throw Error(ErrorCode::PermissionDenied, "target window lost foreground focus");
            }
        };
        p.is_active = [this] { return active; };
        p.window_rect = [this] { return window; };
        p.region = [this] { return region; };
        p.capture = [this](Rect) {
            const int index = captures++;
            if (on_capture) {
                on_capture(*this);
            }
            return frame(index);
        };
        p.now = [this] { return clock; };
        p.sleep = [this](std::chrono::nanoseconds d) {
            sleeps.push_back(d);
            clock += d;
        };
        return p;
    }
};

int benchmark_locate_target() {
    using Clock = std::chrono::steady_clock;
    constexpr std::size_t warmups = 2;
    constexpr std::size_t samples = 15;
    const auto measure = [&](std::string_view name, const Screenshot& frame, const Screenshot& needle,
                             std::optional<float> confidence, std::optional<Rect> expected,
                             std::optional<ErrorCode> expected_error) {
        FakeDesktop desktop;
        desktop.region = desktop.window =
            Rect{0, 0, static_cast<std::int32_t>(frame.width()), static_cast<std::int32_t>(frame.height())};
        desktop.frame = [&](int) { return frame; };
        const auto probe = desktop.probe();
        std::vector<double> times;
        for (std::size_t i = 0; i < warmups + samples; ++i) {
            const auto start = Clock::now();
            bool correct;
            try {
                const TargetHit hit = locate_target(probe, needle, confidence, std::chrono::seconds{0}, no_check);
                correct = expected && hit.found == *expected && hit.window_bounds == desktop.window;
            } catch (const Error& error) {
                correct = expected_error && error.code() == *expected_error;
            }
            const std::chrono::duration<double, std::milli> elapsed = Clock::now() - start;
            CHECK(correct);
            if (i >= warmups) {
                times.push_back(elapsed.count());
            }
        }
        CHECK(desktop.captures == static_cast<int>(warmups + samples) && desktop.sleeps.empty());
        std::sort(times.begin(), times.end());
        const std::size_t p95 = (times.size() * 95 + 99) / 100 - 1;
        std::cout << name << " samples=" << times.size() << " median_ms=" << times[times.size() / 2]
                  << " p95_ms=" << times[p95] << '\n';
    };

    auto panel = Screenshot::solid(1920, 1080, Rgb{29, 36, 44});
    plant(panel, Screenshot::solid(1450, 880, Rgb{244, 245, 246}), 65, 70);
    measure("exact_ambiguous_panel", panel, Screenshot::solid(96, 64, Rgb{244, 245, 246}),
            std::nullopt, std::nullopt, ErrorCode::InvalidArgument);

    const auto icon = noise(36, 28, 13, 255);
    auto desktop = noise(1920, 1080, 73, 255);
    measure("exact_absent_icon", desktop, icon, std::nullopt, std::nullopt, ErrorCode::ImageNotFound);
    plant(desktop, icon, 1450, 850);
    measure("exact_unique_icon", desktop, icon, std::nullopt, Rect{1450, 850, 36, 28}, std::nullopt);

    auto dialog = noise(640, 360, 53, 255);
    const auto button = noise(20, 16, 71, 255);
    plant(dialog, button, 480, 280);
    measure("confidence_unique_button", dialog, button, 0.95F, Rect{480, 280, 20, 16}, std::nullopt);
    return g_failures == 0 ? 0 : 1;
}

void test_locate_target() {
    const Screenshot needle = Screenshot::solid(10, 10, Rgb{0, 0, 255});
    {
        FakeDesktop desk;
        desk.frame = [](int) { return blocks({{37, 61}}); };
        const TargetHit hit = locate_target(desk.probe(), needle, std::nullopt, std::chrono::seconds(5), no_check);
        CHECK(hit.found == (Rect{137, 161, 10, 10})); // region offset added
        CHECK(hit.window_bounds == desk.window);
        CHECK(desk.captures == 1 && desk.sleeps.empty());
    }
    {
        // image_not_found after the timeout, polling every 50 ms at most.
        FakeDesktop desk;
        desk.frame = [](int) { return blocks({}); };
        CHECK_THROWS(locate_target(desk.probe(), needle, std::nullopt, std::chrono::milliseconds(120), no_check),
                     ErrorCode::ImageNotFound, "image not found");
        CHECK(desk.captures == 4);
        CHECK(desk.sleeps.size() == 3);
        CHECK(!desk.sleeps.empty() && desk.sleeps.front() == std::chrono::milliseconds(50));
        CHECK(!desk.sleeps.empty() && desk.sleeps.back() == std::chrono::milliseconds(20));
    }
    {
        // timeout 0 scans exactly once and never sleeps.
        FakeDesktop desk;
        desk.frame = [](int) { return blocks({}); };
        CHECK_THROWS_CODE(locate_target(desk.probe(), needle, std::nullopt, std::chrono::seconds(0), no_check),
                          ErrorCode::ImageNotFound);
        CHECK(desk.captures == 1 && desk.sleeps.empty());
    }
    {
        // Two matches are ambiguous.
        FakeDesktop desk;
        desk.frame = [](int) { return blocks({{10, 10}, {120, 150}}); };
        CHECK_THROWS(locate_target(desk.probe(), needle, std::nullopt, std::chrono::seconds(5), no_check),
                     ErrorCode::InvalidArgument, "multiple image matches; use a more distinctive template");
    }
    {
        // The window moving during the capture discards the frame and retries.
        FakeDesktop desk;
        desk.frame = [](int) { return blocks({{37, 61}}); };
        desk.on_capture = [](FakeDesktop& d) {
            if (d.captures == 1) {
                d.window.left += 5;
            }
        };
        const TargetHit hit = locate_target(desk.probe(), needle, std::nullopt, std::chrono::seconds(5), no_check);
        CHECK(desk.captures == 2);
        CHECK(hit.window_bounds == (Rect{105, 100, 400, 300}));
    }
    {
        // Losing foreground focus is a permission_denied error.
        FakeDesktop desk;
        desk.active = false;
        desk.frame = [](int) { return blocks({{37, 61}}); };
        CHECK_THROWS(locate_target(desk.probe(), needle, std::nullopt, std::chrono::seconds(5), no_check),
                     ErrorCode::PermissionDenied, "target window lost foreground focus");
        CHECK(desk.captures == 0);
        // Focus lost only after the capture: not accepted, retried until timeout.
        FakeDesktop late;
        late.frame = [](int) { return blocks({{37, 61}}); };
        late.on_capture = [](FakeDesktop& d) { d.active = false; };
        CHECK_THROWS_CODE(locate_target(late.probe(), needle, std::nullopt, std::chrono::seconds(0), no_check),
                          ErrorCode::ImageNotFound);
    }
    {
        // Cancellation is checked before every scan.
        FakeDesktop desk;
        desk.frame = [](int) { return blocks({}); };
        int polls = 0;
        const Thrown thrown = catch_error([&] {
            (void)locate_target(desk.probe(), needle, std::nullopt, std::chrono::seconds(5), [&] {
                if (++polls == 2) {
                    throw Error(ErrorCode::Cancelled, "request cancelled");
                }
            });
        });
        CHECK(thrown.threw && thrown.code == ErrorCode::Cancelled);
        CHECK(desk.captures == 1);
    }
}

void test_exact_target_matches_full_raster_search() {
    const Rgb background{2, 3, 5};
    const Rgb foreground{13, 17, 19};
    const auto compare = [](const Screenshot& frame, const Screenshot& needle) {
        const auto full = locate_matches(frame, needle, std::nullopt, no_check);
        FakeDesktop desk;
        desk.region.left = -100;
        desk.frame = [&](int) { return frame; };
        const auto find = [&] {
            return locate_target(desk.probe(), needle, std::nullopt, std::chrono::seconds{0}, no_check);
        };
        if (full.empty()) {
            CHECK_THROWS(find(), ErrorCode::ImageNotFound, "image not found");
        } else if (full.size() > 1) {
            CHECK_THROWS(find(), ErrorCode::InvalidArgument,
                         "multiple image matches; use a more distinctive template");
        } else {
            Rect expected = full.front();
            expected.left += desk.region.left;
            expected.top += desk.region.top;
            CHECK(find().found == expected);
        }
    };

    auto pattern = Screenshot::solid(2, 2, foreground);
    pattern.set_pixel(0, 1, background);
    const std::array<Screenshot, 4> needles{
        Screenshot::solid(1, 1, foreground), Screenshot::solid(3, 1, foreground),
        Screenshot::solid(2, 2, foreground), pattern};
    for (unsigned mask = 0; mask < (1U << 12); ++mask) {
        auto frame = Screenshot::solid(4, 3, background);
        for (int pixel = 0; pixel < 12; ++pixel) {
            if ((mask & (1U << pixel)) != 0) {
                frame.set_pixel(pixel % 4, pixel / 4, foreground);
            }
        }
        for (const auto& needle : needles) {
            compare(frame, needle);
        }
    }

    // At seven pixels of displacement the intersection is 6/20, exactly the
    // threshold. The hit survives because only IoU > 0.3 is suppressed.
    const auto needle = Screenshot::solid(13, 1, foreground);
    compare(Screenshot::solid(19, 1, foreground), needle);
    compare(Screenshot::solid(20, 1, foreground), needle);

    // A stale ambiguous frame must be discarded before interpreting its hits.
    FakeDesktop desk;
    desk.frame = [&](int index) { return Screenshot::solid(index == 0 ? 20 : 13, 1, foreground); };
    desk.on_capture = [](FakeDesktop& d) {
        if (d.captures == 1) {
            d.window.left += 5;
        }
    };
    const auto result = locate_target(desk.probe(), needle, std::nullopt, std::chrono::seconds{1}, no_check);
    CHECK(desk.captures == 2);
    CHECK(result.window_bounds == desk.window);
}

// ---------------------------------------------------------------------------
// Argument handling

void test_argument_decoding() {
    const SearchArgs a = parse_search_args(
        nlohmann::json{{"target", "w1-0"}, {"template", "C:\\t.png"}, {"display", nullptr}, {"scale", 2}});
    CHECK(a.target == "w1-0" && a.template_path == "C:\\t.png");
    CHECK(!a.display && !a.confidence && !a.exact && !a.timeout && a.scale == 2.0);
    const SearchArgs full = parse_search_args(nlohmann::json{{"target", "t"},
                                                             {"template", "x"},
                                                             {"display", "d1-0"},
                                                             {"confidence", 1},
                                                             {"exact", false},
                                                             {"timeout", 0.5},
                                                             {"scale", 0.5}});
    CHECK(full.display && *full.display == "d1-0" && full.confidence == 1.0 && full.exact == false &&
          full.timeout == 0.5);
    CHECK_THROWS(parse_search_args(nlohmann::json{{"target", "t"}, {"template", "x"}, {"region", 1}}),
                 ErrorCode::InvalidArgument,
                 "invalid tool arguments: unknown field `region`, expected one of `target`, `display`, "
                 "`template`, `confidence`, `exact`, `timeout`, `scale`");
    CHECK_THROWS(parse_search_args(nlohmann::json{{"template", "x"}}), ErrorCode::InvalidArgument,
                 "invalid tool arguments: missing field `target`");
    CHECK_THROWS(parse_search_args(nlohmann::json{{"target", 5}, {"template", "x"}}),
                 ErrorCode::InvalidArgument,
                 "invalid tool arguments: invalid type: integer `5`, expected a string");
    CHECK_THROWS(parse_search_args(nlohmann::json{{"target", "t"}, {"template", "x"}, {"exact", "yes"}}),
                 ErrorCode::InvalidArgument,
                 "invalid tool arguments: invalid type: string \"yes\", expected a boolean");
    CHECK_THROWS(parse_search_args(nlohmann::json::array()), ErrorCode::InvalidArgument,
                 "invalid tool arguments: invalid type: sequence, expected struct Search");

    const PasteArgs p =
        parse_paste_args(nlohmann::json{{"target", "t"}, {"text", "hi"}, {"restore_clipboard", false}});
    CHECK(p.text == "hi" && p.restore_clipboard == false);
    CHECK(!parse_paste_args(nlohmann::json{{"target", "t"}, {"text", ""}}).restore_clipboard);
    CHECK_THROWS(parse_paste_args(nlohmann::json{{"target", "t"}, {"text", "x"}, {"clipboard", 1}}),
                 ErrorCode::InvalidArgument,
                 "invalid tool arguments: unknown field `clipboard`, expected one of `target`, `text`, "
                 "`restore_clipboard`");
}

void test_search_plan() {
    SearchArgs a;
    a.target = "t";
    a.template_path = "x";
    SearchPlan plan = plan_search(a);
    CHECK(plan.timeout_seconds == 5.0 && plan.scale == 1.0);
    CHECK(plan.confidence && *plan.confidence == 0.95F);
    a.exact = true;
    plan = plan_search(a);
    CHECK(!plan.confidence);
    a.confidence = 0.5;
    CHECK_THROWS(plan_search(a), ErrorCode::InvalidArgument, "exact and confidence cannot be combined");
    a.exact = false;
    CHECK(plan_search(a).confidence == 0.5F);
    a.confidence = 1.01;
    CHECK_THROWS(plan_search(a), ErrorCode::InvalidArgument, "confidence must be 0..1");
    a.confidence = -0.01;
    CHECK_THROWS(plan_search(a), ErrorCode::InvalidArgument, "confidence must be 0..1");
    a.confidence = 0.0;
    CHECK(plan_search(a).confidence == 0.0F);
    a.confidence.reset();
    a.timeout = 30.0;
    CHECK(plan_search(a).timeout_seconds == 30.0);
    a.timeout = 0.0;
    CHECK(plan_search(a).timeout_seconds == 0.0);
    for (const double bad : {-0.001, 30.001, 1e9, std::nan("")}) {
        a.timeout = bad;
        CHECK_THROWS(plan_search(a), ErrorCode::InvalidArgument, "timeout must be 0..30 seconds");
    }
    // The timeout is checked before the exact/confidence combination.
    a.timeout = 99.0;
    a.exact = true;
    a.confidence = 0.5;
    CHECK_THROWS(plan_search(a), ErrorCode::InvalidArgument, "timeout must be 0..30 seconds");
}

void test_template_paths() {
    CHECK_THROWS(template_file("relative\\image.png"), ErrorCode::InvalidArgument,
                 "template must be an absolute local image path");
    CHECK_THROWS(template_file("\\rooted\\image.png"), ErrorCode::InvalidArgument,
                 "template must be an absolute local image path");
    CHECK_THROWS(template_file("C:image.png"), ErrorCode::InvalidArgument,
                 "template must be an absolute local image path");
    CHECK_THROWS(template_file(""), ErrorCode::InvalidArgument,
                 "template must be an absolute local image path");
    CHECK(template_file("C:\\x\\image.png").has_filename());
    CHECK(is_absolute_windows_path("\\\\server\\share\\image.png"));
    CHECK(is_absolute_windows_path("\\\\?\\C:\\x\\image.png"));
    CHECK(is_absolute_windows_path("//server/share/image.png"));
    CHECK(!is_absolute_windows_path("\\\\server\\share"));
    CHECK(!is_absolute_windows_path("\\\\server"));
    CHECK(!is_absolute_windows_path("\\\\\\share\\x"));
    CHECK(template_file("C:/x/image.png").has_filename());
    // UTF-8 names survive the conversion.
    CHECK(template_file("C:\\\xE6\xA8\xA1\xE6\x9D\xBF.png").filename().u8string() ==
          u8"\u6A21\u677F.png");
    const Thrown missing = catch_error([] { check_template_file_size("C:\\no such dir\\x.png"); });
    CHECK(missing.threw && missing.code == ErrorCode::Io);
    CHECK(missing.message.find("(os error 3)") != std::string::npos);
    CHECK_THROWS_CODE(check_template_pixels(Screenshot::solid(2049, 2048, Rgb{0, 0, 0})),
                      ErrorCode::InvalidArgument);
    CHECK_THROWS(check_template_pixels(Screenshot::solid(2049, 2048, Rgb{0, 0, 0})),
                 ErrorCode::InvalidArgument, "template exceeds 4 megapixels");
    check_template_pixels(Screenshot::solid(2048, 2048, Rgb{0, 0, 0}));
}

void test_locate_result_shape() {
    const nlohmann::json plain = locate_result(Rect{137, 161, 10, 10}, false, std::nullopt);
    CHECK(plain["rect"] == (nlohmann::json{{"left", 137}, {"top", 161}, {"width", 10}, {"height", 10}}));
    CHECK(plain["center"] == (nlohmann::json{{"x", 142}, {"y", 166}}));
    CHECK(plain["clicked"] == false);
    CHECK(plain["display"].is_null());
    CHECK(plain["coordinates"] == "windows desktop physical pixels");
    CHECK(plain.size() == 5);
    const nlohmann::json clicked = locate_result(Rect{-1920, 10, 7, 5}, true, std::string("d1-1"));
    CHECK(clicked["center"] == (nlohmann::json{{"x", -1920 + 3}, {"y", 12}}));
    CHECK(clicked["clicked"] == true && clicked["display"] == "d1-1");
}

// ---------------------------------------------------------------------------
// Image files

std::filesystem::path temp_dir() {
    static const std::filesystem::path dir = [] {
        std::mt19937_64 rng(std::random_device{}());
        const auto path = std::filesystem::temp_directory_path() /
                          ("cppautogui-locate-test-" + std::to_string(rng()));
        std::filesystem::create_directories(path);
        return path;
    }();
    return dir;
}

void write_file(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

std::uint32_t crc32(const std::uint8_t* data, std::size_t size, std::uint32_t crc = 0) {
    crc = ~crc;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int k = 0; k < 8; ++k) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return ~crc;
}

void be32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::uint8_t>(v >> shift));
    }
}

void chunk(std::vector<std::uint8_t>& png, const char* type, const std::vector<std::uint8_t>& data) {
    be32(png, static_cast<std::uint32_t>(data.size()));
    std::vector<std::uint8_t> body(type, type + 4);
    body.insert(body.end(), data.begin(), data.end());
    png.insert(png.end(), body.begin(), body.end());
    be32(png, crc32(body.data(), body.size()));
}

// PNG with stored (uncompressed) deflate blocks.
std::vector<std::uint8_t> make_png(std::uint32_t w, std::uint32_t h, int color_type, int depth,
                                   const std::vector<std::uint8_t>& rows /* unfiltered, no filter bytes */,
                                   std::size_t row_bytes,
                                   const std::vector<std::uint8_t>& palette = {},
                                   const std::vector<std::uint8_t>& trns = {}) {
    std::vector<std::uint8_t> png{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<std::uint8_t> ihdr;
    be32(ihdr, w);
    be32(ihdr, h);
    ihdr.push_back(static_cast<std::uint8_t>(depth));
    ihdr.push_back(static_cast<std::uint8_t>(color_type));
    ihdr.insert(ihdr.end(), {0, 0, 0});
    chunk(png, "IHDR", ihdr);
    if (!palette.empty()) {
        chunk(png, "PLTE", palette);
    }
    if (!trns.empty()) {
        chunk(png, "tRNS", trns);
    }
    std::vector<std::uint8_t> raw;
    for (std::uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rows.begin() + static_cast<std::ptrdiff_t>(y * row_bytes),
                   rows.begin() + static_cast<std::ptrdiff_t>((y + 1) * row_bytes));
    }
    std::vector<std::uint8_t> z{0x78, 0x01};
    std::size_t pos = 0;
    do {
        const std::size_t n = std::min<std::size_t>(65535, raw.size() - pos);
        z.push_back(pos + n == raw.size() ? 1 : 0);
        z.push_back(static_cast<std::uint8_t>(n));
        z.push_back(static_cast<std::uint8_t>(n >> 8));
        z.push_back(static_cast<std::uint8_t>(~n));
        z.push_back(static_cast<std::uint8_t>(~n >> 8));
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                 raw.begin() + static_cast<std::ptrdiff_t>(pos + n));
        pos += n;
    } while (pos < raw.size());
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (const std::uint8_t byte : raw) {
        a = (a + byte) % 65521U;
        b = (b + a) % 65521U;
    }
    be32(z, (b << 16) | a);
    chunk(png, "IDAT", z);
    chunk(png, "IEND", {});
    return png;
}

// Bottom-up 24-bit BMP.
std::vector<std::uint8_t> make_bmp(const Screenshot& image) {
    const std::uint32_t w = image.width();
    const std::uint32_t h = image.height();
    const std::uint32_t stride = (w * 3 + 3) & ~3U;
    const std::uint32_t size = 54 + stride * h;
    std::vector<std::uint8_t> bmp(size, 0);
    const auto le32 = [&](std::size_t at, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            bmp[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
        }
    };
    bmp[0] = 'B';
    bmp[1] = 'M';
    le32(2, size);
    le32(10, 54);
    le32(14, 40);
    le32(18, w);
    le32(22, h);
    bmp[26] = 1;
    bmp[28] = 24;
    le32(34, stride * h);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const Rgb c = image.get_pixel(static_cast<std::int32_t>(x), static_cast<std::int32_t>(y));
            const std::size_t at = 54 + static_cast<std::size_t>(h - 1 - y) * stride + x * 3;
            bmp[at] = c.b;
            bmp[at + 1] = c.g;
            bmp[at + 2] = c.r;
        }
    }
    return bmp;
}

void test_image_decoding() {
    const std::filesystem::path dir = temp_dir();
    const Screenshot base = noise(23, 17, 5, 255);

    // PNG RGB8 and BMP24 round trip exactly.
    write_file(dir / "rgb.png", make_png(23, 17, 2, 8, [&] {
                   return std::vector<std::uint8_t>(base.pixels());
               }(), 23 * 3));
    CHECK(load_image_file(dir / "rgb.png") == base);
    write_file(dir / "rgb.bmp", make_bmp(base));
    CHECK(load_image_file(dir / "rgb.bmp") == base);
    // The format comes from the content, not the extension.
    write_file(dir / "png-as.bmp", make_png(23, 17, 2, 8, base.pixels(), 23 * 3));
    CHECK(load_image_file(dir / "png-as.bmp") == base);
    write_file(dir / "bmp-as.png", make_bmp(base));
    CHECK(load_image_file(dir / "bmp-as.png") == base);

    // RGBA: alpha is dropped, colour channels stay as stored.
    std::vector<std::uint8_t> rgba;
    for (std::size_t i = 0; i < 23 * 17; ++i) {
        rgba.insert(rgba.end(), {base.pixels()[i * 3], base.pixels()[i * 3 + 1], base.pixels()[i * 3 + 2],
                                 static_cast<std::uint8_t>(i * 7 % 256)});
    }
    write_file(dir / "rgba.png", make_png(23, 17, 6, 8, rgba, 23 * 4));
    CHECK(load_image_file(dir / "rgba.png") == base);

    // 16-bit RGB narrows with (v + 128) / 257 like image::to_rgb8.
    std::vector<std::uint8_t> wide;
    std::vector<std::uint8_t> narrow;
    for (std::size_t i = 0; i < 23 * 17; ++i) {
        const std::array<std::uint32_t, 3> v{static_cast<std::uint32_t>(i * 997 % 65536),
                                             static_cast<std::uint32_t>(i * 3001 % 65536),
                                             static_cast<std::uint32_t>(i * 41 % 65536)};
        for (const std::uint32_t s : v) {
            wide.push_back(static_cast<std::uint8_t>(s >> 8));
            wide.push_back(static_cast<std::uint8_t>(s));
            narrow.push_back(static_cast<std::uint8_t>((s + 128) / 257));
        }
    }
    write_file(dir / "rgb16.png", make_png(23, 17, 2, 16, wide, 23 * 6));
    CHECK(load_image_file(dir / "rgb16.png") == Screenshot(23, 17, narrow));

    // 8-bit and 16-bit grayscale expand to equal channels.
    std::vector<std::uint8_t> gray8;
    std::vector<std::uint8_t> gray8_rgb;
    std::vector<std::uint8_t> gray16;
    std::vector<std::uint8_t> gray16_rgb;
    for (std::size_t i = 0; i < 23 * 17; ++i) {
        const auto g = static_cast<std::uint8_t>(i * 13 % 256);
        gray8.push_back(g);
        gray8_rgb.insert(gray8_rgb.end(), {g, g, g});
        const auto s = static_cast<std::uint32_t>(i * 1013 % 65536);
        gray16.push_back(static_cast<std::uint8_t>(s >> 8));
        gray16.push_back(static_cast<std::uint8_t>(s));
        const auto n = static_cast<std::uint8_t>((s + 128) / 257);
        gray16_rgb.insert(gray16_rgb.end(), {n, n, n});
    }
    write_file(dir / "gray.png", make_png(23, 17, 0, 8, gray8, 23));
    CHECK(load_image_file(dir / "gray.png") == Screenshot(23, 17, gray8_rgb));
    write_file(dir / "gray16.png", make_png(23, 17, 0, 16, gray16, 23 * 2));
    CHECK(load_image_file(dir / "gray16.png") == Screenshot(23, 17, gray16_rgb));

    // 8-bit palette image.
    const std::vector<std::uint8_t> palette{255, 0, 0, 0, 255, 0, 0, 0, 255, 10, 20, 30};
    std::vector<std::uint8_t> indices;
    std::vector<std::uint8_t> indexed_rgb;
    for (std::size_t i = 0; i < 4 * 3; ++i) {
        const std::size_t index = i % 4;
        indices.push_back(static_cast<std::uint8_t>(index));
        indexed_rgb.insert(indexed_rgb.end(), palette.begin() + static_cast<std::ptrdiff_t>(index * 3),
                           palette.begin() + static_cast<std::ptrdiff_t>(index * 3 + 3));
    }
    write_file(dir / "indexed.png", make_png(4, 3, 3, 8, indices, 4, palette, {128, 255, 7, 0}));
    CHECK(load_image_file(dir / "indexed.png") == Screenshot(4, 3, indexed_rgb));

    // JPEG: a 16x8 two-colour image (libjpeg-turbo in WIC versus zune-jpeg in
    // rsautogui differ by at most a couple of levels, so compare with a tolerance).
    static const std::vector<std::uint8_t> kJpeg{
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0x00, 0xFF, 0xDB, 0x00, 0x43, 0x00, 0x02, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02,
    0x01, 0x01, 0x01, 0x02, 0x02, 0x02, 0x02, 0x02, 0x04, 0x03, 0x02, 0x02, 0x02, 0x02, 0x05, 0x04,
    0x04, 0x03, 0x04, 0x06, 0x05, 0x06, 0x06, 0x06, 0x05, 0x06, 0x06, 0x06, 0x07, 0x09, 0x08, 0x06,
    0x07, 0x09, 0x07, 0x06, 0x06, 0x08, 0x0B, 0x08, 0x09, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x06, 0x08,
    0x0B, 0x0C, 0x0B, 0x0A, 0x0C, 0x09, 0x0A, 0x0A, 0x0A, 0xFF, 0xDB, 0x00, 0x43, 0x01, 0x02, 0x02,
    0x02, 0x02, 0x02, 0x02, 0x05, 0x03, 0x03, 0x05, 0x0A, 0x07, 0x06, 0x07, 0x0A, 0x0A, 0x0A, 0x0A,
    0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A,
    0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A,
    0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0xFF, 0xC0,
    0x00, 0x11, 0x08, 0x00, 0x08, 0x00, 0x10, 0x03, 0x01, 0x11, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11,
    0x01, 0xFF, 0xC4, 0x00, 0x1F, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
    0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05,
    0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7D, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
    0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23,
    0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17,
    0x18, 0x19, 0x1A, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A,
    0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A,
    0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A,
    0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7,
    0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5,
    0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1,
    0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA, 0xFF, 0xC4, 0x00, 0x1F, 0x01, 0x00, 0x03,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x11, 0x00,
    0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00,
    0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13,
    0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0, 0x15,
    0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19, 0x1A, 0x26, 0x27,
    0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88,
    0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6,
    0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4,
    0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE2,
    0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9,
    0xFA, 0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3F, 0x00, 0xF9,
    0x6E, 0xBF, 0x9F, 0xCF, 0xF5, 0xF0, 0xF2, 0xFA, 0xFF, 0x00, 0x6B, 0x0F, 0xF0, 0x6C, 0xFF, 0xD9};
    write_file(dir / "two.jpg", kJpeg);
    const Screenshot jpeg = load_image_file(dir / "two.jpg");
    CHECK(jpeg.width() == 16 && jpeg.height() == 8);
    const auto near_color = [](Rgb a, Rgb b) {
        const auto d = [](int x, int y) { return std::abs(x - y) <= 6; };
        return d(a.r, b.r) && d(a.g, b.g) && d(a.b, b.b);
    };
    CHECK(near_color(jpeg.get_pixel(2, 3), Rgb{220, 30, 30}));
    CHECK(near_color(jpeg.get_pixel(13, 5), Rgb{30, 60, 200}));

    // Unsupported or broken content.
    write_file(dir / "anim.gif", {'G', 'I', 'F', '8', '9', 'a', 1, 0, 1, 0, 0, 0, 0, 0x3B});
    CHECK_THROWS(load_image_file(dir / "anim.gif"), ErrorCode::Screenshot,
                 "The image format Gif is not supported");
    write_file(dir / "junk.png", {1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
    CHECK_THROWS(load_image_file(dir / "junk.png"), ErrorCode::Screenshot,
                 "The image format could not be determined");
    write_file(dir / "empty.png", {});
    CHECK_THROWS_CODE(load_image_file(dir / "empty.png"), ErrorCode::Screenshot);
    auto truncated = make_png(23, 17, 2, 8, base.pixels(), 23 * 3);
    truncated.resize(truncated.size() / 2);
    write_file(dir / "truncated.png", truncated);
    CHECK_THROWS_CODE(load_image_file(dir / "truncated.png"), ErrorCode::Screenshot);
    CHECK_THROWS_CODE(load_image_file(dir / "does-not-exist.png"), ErrorCode::Io);

    // PPM only through its extension: the SDK reader is the fallback.
    base.save_ppm(dir / "base.ppm");
    CHECK(load_image_file(dir / "base.ppm") == base);
    base.save_ppm(dir / "base.PPM");
    CHECK(load_image_file(dir / "base.PPM") == base);
    base.save_ppm(dir / "base.dat");
    CHECK_THROWS_CODE(load_image_file(dir / "base.dat"), ErrorCode::Screenshot);

    // Non-ASCII file names.
    const std::filesystem::path unicode = dir / std::u8string(u8"\u6A21\u677F \u2713.png");
    write_file(unicode, make_png(23, 17, 2, 8, base.pixels(), 23 * 3));
    CHECK(load_image_file(unicode) == base);
    CHECK(load_image_file(unicode).width() == 23);

    CHECK(sniff_image_format(std::vector<std::uint8_t>{0xFF, 0xD8, 0xFF, 0xE0}) == ImageFormat::Jpeg);
    CHECK(sniff_image_format(std::vector<std::uint8_t>{'B', 'M'}) == ImageFormat::Bmp);
    CHECK(sniff_image_format(std::vector<std::uint8_t>{'P', '6'}) == ImageFormat::Unknown);
}

void test_scaling() {
    CHECK_THROWS(scale_image(Screenshot::solid(4, 4, Rgb{1, 2, 3}), 0.09), ErrorCode::InvalidArgument,
                 "scale must be between 0.1 and 4.0");
    CHECK_THROWS(scale_image(Screenshot::solid(4, 4, Rgb{1, 2, 3}), 4.01), ErrorCode::InvalidArgument,
                 "scale must be between 0.1 and 4.0");
    CHECK_THROWS(scale_image(Screenshot::solid(4, 4, Rgb{1, 2, 3}), std::nan("")), ErrorCode::InvalidArgument,
                 "scale must be between 0.1 and 4.0");
    const Screenshot img = noise(17, 13, 21, 255);
    CHECK(scale_image(img, 1.0) == img);
    const Screenshot half = scale_image(img, 0.5);
    CHECK(half.width() == 9 && half.height() == 7); // round(8.5) = 9, round(6.5) = 7
    CHECK(scale_image(img, 0.1).width() == 2 && scale_image(img, 0.1).height() == 1);
    CHECK(scale_image(Screenshot::solid(1, 1, Rgb{9, 9, 9}), 0.1).width() == 1);
    CHECK(scale_image(Screenshot::solid(5, 5, Rgb{9, 9, 9}), 4.0).width() == 20);
    // A flat colour stays flat under the triangle filter.
    const Screenshot flat = scale_image(Screenshot::solid(5, 7, Rgb{10, 200, 33}), 2.3);
    bool all_same = true;
    for (std::int32_t y = 0; y < static_cast<std::int32_t>(flat.height()); ++y) {
        for (std::int32_t x = 0; x < static_cast<std::int32_t>(flat.width()); ++x) {
            all_same = all_same && flat.get_pixel(x, y) == (Rgb{10, 200, 33});
        }
    }
    CHECK(all_same);
    // Pixel-exact against image::imageops::resize(Triangle) of rsautogui.
    std::map<std::string, std::uint64_t> expected;
    for (const auto& entry : oracle_cases()) {
        expected[entry.key] = entry.hash;
    }
    int compared = 0;
    for (const auto& [w, h] : std::vector<std::pair<std::uint32_t, std::uint32_t>>{{17, 13}, {40, 25}, {3, 3}}) {
        const Screenshot source = noise(w, h, 21, 255);
        for (const double scale : {0.1, 0.37, 0.5, 0.75, 1.5, 2.0, 3.3, 4.0}) {
            const auto nw = static_cast<std::uint32_t>(std::max(std::round(w * scale), 1.0));
            const auto nh = static_cast<std::uint32_t>(std::max(std::round(h * scale), 1.0));
            char label[64];
            std::snprintf(label, sizeof label, "%g", scale);
            const std::string key = "resize|" + std::to_string(w) + "x" + std::to_string(h) + "|" + label +
                                    "|" + std::to_string(nw) + "x" + std::to_string(nh);
            const auto it = expected.find(key);
            if (it == expected.end()) {
                std::cerr << "missing oracle key " << key << "\n";
                ++g_failures;
                continue;
            }
            const Screenshot scaled = scale_image(source, scale);
            check_impl(scaled.width() == nw && scaled.height() == nh && fnv_bytes(scaled.pixels()) == it->second,
                       ("resize matches rsautogui " + key).c_str(), __FILE__, __LINE__);
            ++compared;
        }
    }
    CHECK(compared == 24);
}

// ---------------------------------------------------------------------------
// paste_text

void test_paste_validation() {
    CHECK(validate_paste_text("") == 0);
    CHECK(validate_paste_text(std::string(20000, 'a')) == 20000);
    CHECK_THROWS(validate_paste_text(std::string(20001, 'a')), ErrorCode::InvalidArgument,
                 "text exceeds 20000 characters; paste smaller chunks");
    // paste_cap_counts_characters_not_bytes: 20000 three-byte characters pass.
    std::string cjk;
    for (int i = 0; i < 20000; ++i) {
        cjk += "\xE4\xB8\xAD";
    }
    CHECK(cjk.size() == 60000 && validate_paste_text(cjk) == 20000);
    CHECK_THROWS_CODE(validate_paste_text(cjk + "\xE4\xB8\xAD"), ErrorCode::InvalidArgument);
    // Astral characters count once.
    CHECK(count_chars("a\xF0\x9F\x99\x82" "b") == 3);
    CHECK_THROWS(validate_paste_text(std::string("a\0b", 3)), ErrorCode::InvalidArgument,
                 "text must not contain NUL");
    // The length limit is checked before the NUL.
    CHECK_THROWS(validate_paste_text(std::string(20001, '\0')), ErrorCode::InvalidArgument,
                 "text exceeds 20000 characters; paste smaller chunks");
}

void test_not_restored_note() {
    CHECK(not_restored_note(false, true).find("restore was disabled") != std::string_view::npos);
    CHECK(not_restored_note(false, false).find("restore was disabled") != std::string_view::npos);
    CHECK(not_restored_note(true, false).find("held no text") != std::string_view::npos);
    CHECK(not_restored_note(true, true).find("restoring the previous clipboard text failed") !=
          std::string_view::npos);
    CHECK(not_restored_note(false, true) ==
          "input sent; clipboard restore was disabled, so the pasted text remains on the clipboard");
    CHECK(not_restored_note(true, false) ==
          "input sent; the previous clipboard held no text (empty or non-text), so nothing was restored "
          "and the pasted text remains on the clipboard");
    CHECK(not_restored_note(true, true) ==
          "input sent; restoring the previous clipboard text failed, so the pasted text remains on the "
          "clipboard");
    CHECK(paste_note(true, true, true) == "input sent; capture/inspect the app to confirm its result");
    CHECK(paste_note(false, false, false) ==
          "input sent; capture/inspect the app to confirm its result. input sent; clipboard restore was "
          "disabled, so the pasted text remains on the clipboard");
    const nlohmann::json result = paste_result(3, true, true, true);
    CHECK(result == (nlohmann::json{{"characters_sent", 3},
                                    {"clipboard_restored", true},
                                    {"note", "input sent; capture/inspect the app to confirm its result"}}));
}

struct FakeClipboard {
    std::optional<std::string> text;
    bool fail_get{false};
    bool fail_set{false};
    bool fail_restore{false};
    std::vector<std::string> writes;
    int reads{0};

    ClipboardOps ops() {
        ClipboardOps o;
        o.get_text = [this]() -> std::optional<std::string> {
            ++reads;
            if (fail_get) {
                throw Error(ErrorCode::Clipboard, "OpenClipboard failed (Win32 error 5)");
            }
            return text;
        };
        o.set_text = [this](std::string_view value) {
            if (fail_set || (fail_restore && !writes.empty())) {
                throw Error(ErrorCode::Clipboard, "SetClipboardData failed");
            }
            writes.emplace_back(value);
            text = std::string(value);
        };
        return o;
    }
};

struct FakeSteps {
    std::vector<std::string> events;
    bool fail_before{false};
    bool fail_chord{false};
    bool fail_after{false};
    FakeClipboard* clipboard{nullptr};

    PasteSteps steps() {
        PasteSteps s;
        s.before_action = [this] {
            events.emplace_back("before");
            if (fail_before) {
                throw Error(ErrorCode::Stopped, "stopped");
            }
        };
        s.send_paste_chord = [this] {
            events.emplace_back("chord:" + (clipboard->text ? *clipboard->text : "<none>"));
            if (fail_chord) {
                throw Error(ErrorCode::Input, "chord failed");
            }
        };
        s.settle = [this] { events.emplace_back("settle"); };
        s.after_write = [this] {
            events.emplace_back("after");
            if (fail_after) {
                throw Error(ErrorCode::FailSafe, "corner");
            }
        };
        return s;
    }
};

void test_paste_through_clipboard() {
    {
        // Restores the previous text after the chord saw the pasted text.
        FakeClipboard clip;
        clip.text = "old";
        FakeSteps steps;
        steps.clipboard = &clip;
        CHECK(paste_through_clipboard("new", true, clip.ops(), steps.steps()));
        CHECK(clip.text == "old");
        CHECK((clip.writes == std::vector<std::string>{"new", "old"}));
        CHECK((steps.events == std::vector<std::string>{"before", "chord:new", "settle", "after"}));
    }
    {
        // restore=false never reads the clipboard and leaves the text there.
        FakeClipboard clip;
        clip.text = "old";
        FakeSteps steps;
        steps.clipboard = &clip;
        CHECK(!paste_through_clipboard("new", false, clip.ops(), steps.steps()));
        CHECK(clip.reads == 0 && clip.text == "new");
    }
    {
        // No previous text: nothing to restore.
        FakeClipboard clip;
        FakeSteps steps;
        steps.clipboard = &clip;
        CHECK(!paste_through_clipboard("new", true, clip.ops(), steps.steps()));
        CHECK(clip.text == "new" && clip.writes.size() == 1);
    }
    {
        // A failed restore is reported as not restored, not as an error.
        FakeClipboard clip;
        clip.text = "old";
        clip.fail_restore = true;
        FakeSteps steps;
        steps.clipboard = &clip;
        CHECK(!paste_through_clipboard("new", true, clip.ops(), steps.steps()));
        CHECK(clip.text == "new");
    }
    {
        // Read failure: nothing was sent.
        FakeClipboard clip;
        clip.fail_get = true;
        FakeSteps steps;
        steps.clipboard = &clip;
        CHECK_THROWS_CODE(paste_through_clipboard("new", true, clip.ops(), steps.steps()), ErrorCode::Clipboard);
        CHECK((steps.events == std::vector<std::string>{"before"}));
    }
    {
        // Write failure: no chord.
        FakeClipboard clip;
        clip.fail_set = true;
        FakeSteps steps;
        steps.clipboard = &clip;
        CHECK_THROWS_CODE(paste_through_clipboard("new", false, clip.ops(), steps.steps()), ErrorCode::Clipboard);
        CHECK((steps.events == std::vector<std::string>{"before"}));
    }
    {
        // Safety failure before the action: clipboard untouched.
        FakeClipboard clip;
        clip.text = "old";
        FakeSteps steps;
        steps.clipboard = &clip;
        steps.fail_before = true;
        CHECK_THROWS_CODE(paste_through_clipboard("new", true, clip.ops(), steps.steps()), ErrorCode::Stopped);
        CHECK(clip.reads == 0 && clip.writes.empty());
    }
    {
        // A delayed clipboard read can complete after emergency stop.
        FakeClipboard clip;
        clip.text = "old";
        FakeSteps steps;
        auto guarded = steps.steps();
        guarded.before_clipboard = [] { throw Error(ErrorCode::Stopped, "stopped"); };
        CHECK_THROWS_CODE(paste_through_clipboard("new", true, clip.ops(), guarded),
                          ErrorCode::Stopped);
        CHECK(clip.reads == 1 && clip.writes.empty());
    }
    {
        // A chord error is rethrown only after the restore ran.
        FakeClipboard clip;
        clip.text = "old";
        FakeSteps steps;
        steps.clipboard = &clip;
        steps.fail_chord = true;
        CHECK_THROWS(paste_through_clipboard("new", true, clip.ops(), steps.steps()), ErrorCode::Input,
                     "chord failed");
        CHECK(clip.text == "old");
        CHECK((steps.events == std::vector<std::string>{"before", "chord:new", "settle", "after"}));
    }
    {
        // A fail-safe trip after the paste is swallowed.
        FakeClipboard clip;
        clip.text = "old";
        FakeSteps steps;
        steps.clipboard = &clip;
        steps.fail_after = true;
        CHECK(paste_through_clipboard("new", true, clip.ops(), steps.steps()));
    }
    {
        // The library-level limits repeat the tool limits before any step.
        FakeClipboard clip;
        FakeSteps steps;
        steps.clipboard = &clip;
        CHECK_THROWS(paste_through_clipboard(std::string(20001, 'a'), true, clip.ops(), steps.steps()),
                     ErrorCode::InvalidArgument, "paste text exceeds 20000 characters");
        CHECK_THROWS(paste_through_clipboard(std::string("a\0", 2), true, clip.ops(), steps.steps()),
                     ErrorCode::InvalidArgument, "text must not contain NUL");
        CHECK(steps.events.empty() && clip.reads == 0 && clip.writes.empty());
    }
}

// The system clipboard is only read here (never written).
void test_clipboard_read_is_safe() {
    const Thrown thrown = catch_error([] { (void)system_clipboard().get_text(); });
    CHECK(!thrown.threw || thrown.code == ErrorCode::Clipboard);
}

// ---------------------------------------------------------------------------
// call_locate / call_paste: argument handling before any desktop effect

void test_tools_validate_before_touching_session() {
    autogui::AutoGui gui(std::make_unique<autogui::FakeBackend>(100, 100));
    autogui::stop::StopLatch stop;
    Session session(gui, stop);
    SessionTouches& touches = stub_session_touches();
    touches = SessionTouches{};

    // paste_text_rejects_nul_before_touching_session_or_clipboard
    CHECK_THROWS(call_paste(session, "paste_text", json{{"target", "w1-0"}, {"text", std::string("a\0b", 3)}}, {}),
                 ErrorCode::InvalidArgument, "text must not contain NUL");
    CHECK_THROWS_CODE(call_paste(session, "paste_text", json{{"target", "w1-0"}, {"text", std::string(20001, 'x')}}, {}),
                      ErrorCode::InvalidArgument);
    CHECK_THROWS(call_paste(session, "paste_text", json{{"target", "w1-0"}, {"text", "x"}, {"bogus", 1}}, {}),
                 ErrorCode::InvalidArgument,
                 "invalid tool arguments: unknown field `bogus`, expected one of `target`, `text`, "
                 "`restore_clipboard`");
    CHECK_THROWS(call_paste(session, "type_text", json{{"target", "w1-0"}, {"text", "x"}}, {}),
                 ErrorCode::FeatureDisabled, "paste_text");
    CHECK(touches.targets == 0 && touches.displays == 0);
    // Valid arguments reach the session (the stub reports an unknown target).
    CHECK_THROWS(call_paste(session, "paste_text", json{{"target", "w1-0"}, {"text", "ok"}}, {}),
                 ErrorCode::InvalidArgument, "unknown/stale target; call windows_list again");
    CHECK(touches.targets == 1 && touches.last_key == "w1-0");

    // locate: nothing reaches the target before the numeric/template checks.
    touches = SessionTouches{};
    const json base{{"target", "w1-0"}, {"template", "C:\\no such dir\\t.png"}};
    const auto with = [&](json extra) {
        json copy = base;
        copy.update(extra);
        return copy;
    };
    CHECK_THROWS(call_locate(session, "locate", with({{"timeout", 31}}), {}), ErrorCode::InvalidArgument,
                 "timeout must be 0..30 seconds");
    CHECK_THROWS(call_locate(session, "click_image", with({{"exact", true}, {"confidence", 0.9}}), {}),
                 ErrorCode::InvalidArgument, "exact and confidence cannot be combined");
    CHECK_THROWS(call_locate(session, "locate", with({{"confidence", 2}}), {}), ErrorCode::InvalidArgument,
                 "confidence must be 0..1");
    CHECK_THROWS(call_locate(session, "locate", json{{"target", "w1-0"}, {"template", "rel.png"}}, {}),
                 ErrorCode::InvalidArgument, "template must be an absolute local image path");
    CHECK_THROWS_CODE(call_locate(session, "locate", base, {}), ErrorCode::Io);
    CHECK_THROWS_CODE(call_locate(session, "locate", with({{"unknown", 1}}), {}), ErrorCode::InvalidArgument);
    CHECK(touches.targets == 0 && touches.displays == 0);
    // The display reference is resolved first, then the other arguments.
    CHECK_THROWS(call_locate(session, "locate", with({{"display", "d9-9"}, {"timeout", 99}}), {}),
                 ErrorCode::InvalidArgument, "unknown/stale display; call displays_list again");
    CHECK(touches.displays == 1 && touches.targets == 0);

    // Template file checks with a real PNG: scale range, then the target lookup.
    const Screenshot image = noise(8, 8, 3, 255);
    const std::filesystem::path file = temp_dir() / "tool.png";
    write_file(file, make_png(8, 8, 2, 8, image.pixels(), 8 * 3));
    const json real{{"target", "w1-0"}, {"template", file.string()}};
    touches = SessionTouches{};
    json bad_scale = real;
    bad_scale["scale"] = 4.5;
    CHECK_THROWS(call_locate(session, "locate", bad_scale, {}), ErrorCode::InvalidArgument,
                 "scale must be between 0.1 and 4.0");
    CHECK(touches.targets == 0);
    CHECK_THROWS(call_locate(session, "locate", real, {}), ErrorCode::InvalidArgument,
                 "unknown/stale target; call windows_list again");
    CHECK(touches.targets == 1);
    // A template over 4 megapixels is rejected before the target lookup.
    const std::filesystem::path huge = temp_dir() / "huge.png";
    write_file(huge, make_png(2049, 2048, 0, 8, std::vector<std::uint8_t>(2049U * 2048U), 2049));
    touches = SessionTouches{};
    CHECK_THROWS(call_locate(session, "locate", json{{"target", "w1-0"}, {"template", huge.string()}}, {}),
                 ErrorCode::InvalidArgument, "template exceeds 4 megapixels");
    CHECK(touches.targets == 0);
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
        return benchmark_locate_target();
    }
    test_exact_basics();
    test_needle_larger_and_invalid_images();
    test_search_can_be_interrupted();
    test_confidence_regressions();
    test_fft_order_region_and_low_contrast();
    test_tiled_fft_matches_direct_scorer();
    test_suppress_overlap();
    test_matches_rust_oracle();
    test_locate_target();
    test_exact_target_matches_full_raster_search();
    test_argument_decoding();
    test_search_plan();
    test_template_paths();
    test_locate_result_shape();
    test_image_decoding();
    test_scaling();
    test_paste_validation();
    test_not_restored_note();
    test_paste_through_clipboard();
    test_clipboard_read_is_safe();
    test_tools_validate_before_touching_session();
    std::error_code ec;
    std::filesystem::remove_all(temp_dir(), ec);
    std::cout << g_checks << " checks, " << g_failures << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
