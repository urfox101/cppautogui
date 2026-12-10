// Tests for the locate / click_image / paste_text parity tools and their
// helpers. Ports the Rust unit tests of rsautogui src/locate.rs,
// locate/confidence.rs (observable results), tests/locate_synthetic.rs,
// mcp/paste.rs and the clipboard helpers. Nothing here moves the mouse,
// presses a key, changes focus or touches the real clipboard.

#include "display.hpp"
#include "image_file.hpp"
#include "locate_test_stubs.hpp"
#include "locate_tools.hpp"
#include "paste_tools.hpp"
#include "session.hpp"

#include <autogui/backend.hpp>
#include <autogui/clipboard.hpp>
#include <autogui/diff.hpp>
#include <autogui/fft_locate.hpp>
#include <autogui/gui.hpp>
#include <autogui/locate.hpp>
#include <autogui/stop.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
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
// Test-only oracle: the confidence and exact kernels of locate_tools.cpp at
// v0.5.2 (commit 56bd09b), copied verbatim. The optimized kernels must return
// exactly what these return (test_kernels_match_legacy).

namespace legacy {

constexpr std::uint64_t kDirectWorkload = 2'000'000;
constexpr float kOverlapThreshold = 0.3F;

[[nodiscard]] std::uint8_t luma(const std::uint8_t* p) noexcept {
    return static_cast<std::uint8_t>((static_cast<std::uint32_t>(p[0]) * 299U +
                                      static_cast<std::uint32_t>(p[1]) * 587U +
                                      static_cast<std::uint32_t>(p[2]) * 114U) /
                                     1000U);
}

[[nodiscard]] double channel_value(const Screenshot& image, std::size_t index, std::size_t channel,
                                   bool gray) noexcept {
    const std::uint8_t* p = &image.pixels()[index * 3];
    return gray ? static_cast<double>(luma(p)) : static_cast<double>(p[channel]);
}

// Per-channel template statistics (confidence.rs `Template`).
struct Template {
    std::size_t channels{3};
    bool gray{false};
    std::vector<double> means;
    std::vector<std::vector<double>> centered;
    double variance{0.0};
    bool flat{false};

    Template(const Screenshot& needle, bool gray_mode)
        : channels(gray_mode ? 1 : 3), gray(gray_mode) {
        const std::size_t count = static_cast<std::size_t>(needle.width()) * needle.height();
        for (std::size_t channel = 0; channel < channels; ++channel) {
            double mean = 0.0;
            for (std::size_t i = 0; i < count; ++i) {
                mean += channel_value(needle, i, channel, gray);
            }
            mean /= static_cast<double>(count);
            std::vector<double> plane(count);
            for (std::size_t i = 0; i < count; ++i) {
                plane[i] = channel_value(needle, i, channel, gray) - mean;
                variance += plane[i] * plane[i];
            }
            means.push_back(mean);
            centered.push_back(std::move(plane));
        }
        flat = variance <= 1e-9;
    }

    [[nodiscard]] double score_at(const Screenshot& hay, const Screenshot& needle, std::size_t x,
                                  std::size_t y) const {
        const auto count = static_cast<std::uint64_t>(needle.width()) * needle.height();
        double covariance = 0.0;
        double patch_variance = 0.0;
        double squared_error = 0.0;
        const std::size_t nw = needle.width();
        for (std::size_t channel = 0; channel < channels; ++channel) {
            std::uint64_t sum = 0;
            std::uint64_t square_sum = 0;
            for (std::size_t ny = 0; ny < needle.height(); ++ny) {
                for (std::size_t nx = 0; nx < nw; ++nx) {
                    const std::size_t i = ny * nw + nx;
                    const double h =
                        channel_value(hay, (y + ny) * hay.width() + x + nx, channel, gray);
                    const double n = centered[channel][i];
                    covariance += (h - means[channel]) * n;
                    sum += static_cast<std::uint64_t>(h);
                    square_sum += static_cast<std::uint64_t>(h * h);
                    const double diff = h - n - means[channel];
                    squared_error += diff * diff;
                }
            }
            const std::uint64_t numerator = square_sum * count - sum * sum;
            patch_variance += static_cast<double>(numerator) / static_cast<double>(count);
        }
        if (flat) {
            // A constant template has no normalized correlation: compare colour
            // distance instead of accepting every constant patch.
            return 1.0 - std::sqrt(squared_error / (static_cast<double>(count) *
                                                    static_cast<double>(channels))) /
                             255.0;
        }
        if (patch_variance <= 1e-9) {
            return 0.0;
        }
        return std::clamp(covariance / std::sqrt(variance * patch_variance), -1.0, 1.0);
    }
};

struct Candidate {
    Rect rect;
    double score;
};

[[nodiscard]] std::vector<Rect> ranked(std::vector<Candidate> candidates,
                                       const LocateCheck& check) {
    if (check) {
        check();
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if (a.score != b.score) {
            return a.score > b.score;
        }
        if (a.rect.top != b.rect.top) {
            return a.rect.top < b.rect.top;
        }
        return a.rect.left < b.rect.left;
    });
    std::vector<Rect> rects;
    rects.reserve(candidates.size());
    for (const Candidate& candidate : candidates) {
        rects.push_back(candidate.rect);
    }
    return suppress_overlap(std::move(rects), check);
}

// Flat templates over large searches: squared error from prefix sums.
[[nodiscard]] std::vector<Candidate> flat_candidates(const Screenshot& hay, const Screenshot& needle,
                                                     const Template& tpl, float threshold,
                                                     const LocateCheck& check) {
    const std::size_t hw = hay.width();
    const std::size_t hh = hay.height();
    const std::size_t nw = needle.width();
    const std::size_t nh = needle.height();
    const std::size_t stride = hw + 1;
    std::vector<std::vector<std::uint64_t>> sums(tpl.channels);
    std::vector<std::vector<std::uint64_t>> squares(tpl.channels);
    std::vector<std::uint64_t> constant(tpl.channels);
    for (std::size_t channel = 0; channel < tpl.channels; ++channel) {
        constant[channel] = static_cast<std::uint64_t>(channel_value(needle, 0, channel, tpl.gray));
        auto& s = sums[channel];
        auto& q = squares[channel];
        s.assign(stride * (hh + 1), 0);
        q.assign(stride * (hh + 1), 0);
        for (std::size_t y = 0; y < hh; ++y) {
            if (y % 64 == 0 && check) {
                check();
            }
            std::uint64_t row_sum = 0;
            std::uint64_t row_square = 0;
            for (std::size_t x = 0; x < hw; ++x) {
                const auto v =
                    static_cast<std::uint64_t>(channel_value(hay, y * hw + x, channel, tpl.gray));
                row_sum += v;
                row_square += v * v;
                s[(y + 1) * stride + x + 1] = s[y * stride + x + 1] + row_sum;
                q[(y + 1) * stride + x + 1] = q[y * stride + x + 1] + row_square;
            }
        }
    }
    const auto window = [&](const std::vector<std::uint64_t>& t, std::size_t x, std::size_t y) {
        return t[(y + nh) * stride + x + nw] + t[y * stride + x] - t[y * stride + x + nw] -
               t[(y + nh) * stride + x];
    };
    const std::uint64_t count = static_cast<std::uint64_t>(nw) * nh;
    const double scale = static_cast<double>(count) * static_cast<double>(tpl.channels);
    std::vector<Candidate> found;
    for (std::size_t y = 0; y + nh <= hh; ++y) {
        if (y % 16 == 0 && check) {
            check();
        }
        for (std::size_t x = 0; x + nw <= hw; ++x) {
            // Squared error is non-negative; unsigned arithmetic stays exact
            // because q + n*v^2 >= 2*v*s for every window.
            double error = 0.0;
            for (std::size_t channel = 0; channel < tpl.channels; ++channel) {
                const std::uint64_t s = window(sums[channel], x, y);
                const std::uint64_t q = window(squares[channel], x, y);
                const std::uint64_t v = constant[channel];
                error += static_cast<double>(q + count * v * v - 2 * v * s);
            }
            const double score = std::clamp(1.0 - std::sqrt(error / scale) / 255.0, -1.0, 1.0);
            if (score + 1e-12 >= static_cast<double>(threshold)) {
                found.push_back({Rect{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y),
                                      static_cast<std::int32_t>(nw), static_cast<std::int32_t>(nh)},
                                 score});
            }
        }
    }
    return found;
}

// Normalized cross-correlation of large searches: tiled FFT correlation (the
// cross term) with exact integer patch statistics from prefix sums, every
// accepted window verified by the direct scorer. Mirrors confidence.rs
// (tiled_correlation + window_statistics + score_at). The calling thread
// polls `check` while worker threads process tiles.
[[nodiscard]] std::vector<Candidate> fft_candidates(const Screenshot& hay, const Screenshot& needle,
                                                    const Template& tpl, float threshold,
                                                    const LocateCheck& check) {
    using Complex = std::complex<double>;
    const std::size_t hw = hay.width();
    const std::size_t hh = hay.height();
    const std::size_t nw = needle.width();
    const std::size_t nh = needle.height();
    const std::size_t columns = hw - nw + 1;
    const std::size_t rows = hh - nh + 1;
    std::size_t side = autogui::next_pow2(std::max<std::size_t>(256, 2 * std::max(nw, nh)));
    const std::size_t hay_side = autogui::next_pow2(std::max(hw, hh));
    side = std::min(side, hay_side);
    const std::size_t step_x = side - nw + 1;
    const std::size_t step_y = side - nh + 1;

    // Prefix sums of every channel: exact patch sum and sum of squares.
    const std::size_t stride = hw + 1;
    std::vector<std::vector<std::uint64_t>> sums(tpl.channels);
    std::vector<std::vector<std::uint64_t>> squares(tpl.channels);
    for (std::size_t channel = 0; channel < tpl.channels; ++channel) {
        auto& s = sums[channel];
        auto& q = squares[channel];
        s.assign(stride * (hh + 1), 0);
        q.assign(stride * (hh + 1), 0);
        for (std::size_t y = 0; y < hh; ++y) {
            if (y % 64 == 0 && check) {
                check();
            }
            std::uint64_t row_sum = 0;
            std::uint64_t row_square = 0;
            for (std::size_t x = 0; x < hw; ++x) {
                const auto v = static_cast<std::uint64_t>(channel_value(hay, y * hw + x, channel, tpl.gray));
                row_sum += v;
                row_square += v * v;
                s[(y + 1) * stride + x + 1] = s[y * stride + x + 1] + row_sum;
                q[(y + 1) * stride + x + 1] = q[y * stride + x + 1] + row_square;
            }
        }
    }
    const auto window = [&](const std::vector<std::uint64_t>& t, std::size_t x, std::size_t y) {
        return t[(y + nh) * stride + x + nw] + t[y * stride + x] - t[y * stride + x + nw] -
               t[(y + nh) * stride + x];
    };
    const std::uint64_t count = static_cast<std::uint64_t>(nw) * nh;

    // Conjugated spectra of the zero-padded, mean-subtracted template.
    std::vector<std::vector<Complex>> spectra(tpl.channels, std::vector<Complex>(side * side));
    for (std::size_t channel = 0; channel < tpl.channels; ++channel) {
        auto& spectrum = spectra[channel];
        for (std::size_t y = 0; y < nh; ++y) {
            for (std::size_t x = 0; x < nw; ++x) {
                spectrum[y * side + x] = Complex(tpl.centered[channel][y * nw + x], 0.0);
            }
        }
        autogui::fft_2d(spectrum, side, side, false);
        for (Complex& value : spectrum) {
            value = std::conj(value);
        }
        if (check) {
            check();
        }
    }

    std::vector<std::pair<std::size_t, std::size_t>> tiles;
    for (std::size_t ty = 0; ty < rows; ty += step_y) {
        for (std::size_t tx = 0; tx < columns; tx += step_x) {
            tiles.emplace_back(tx, ty);
        }
    }
    const double wanted = static_cast<double>(threshold);
    std::atomic<std::size_t> next_tile{0};
    std::atomic<std::size_t> finished{0};
    std::atomic<bool> abort{false};
    std::mutex mutex;
    std::vector<Candidate> found;
    std::exception_ptr failure;

    const auto work = [&] {
        std::vector<Complex> accumulator(side * side);
        std::vector<Complex> tile(side * side);
        std::vector<Candidate> local;
        try {
            for (;;) {
                const std::size_t index = next_tile.fetch_add(1);
                if (index >= tiles.size() || abort.load()) {
                    break;
                }
                const auto [tx, ty] = tiles[index];
                std::fill(accumulator.begin(), accumulator.end(), Complex{});
                for (std::size_t channel = 0; channel < tpl.channels; ++channel) {
                    for (std::size_t y = 0; y < side; ++y) {
                        for (std::size_t x = 0; x < side; ++x) {
                            const std::size_t gx = tx + x;
                            const std::size_t gy = ty + y;
                            tile[y * side + x] =
                                gx < hw && gy < hh
                                    ? Complex(channel_value(hay, gy * hw + gx, channel, tpl.gray), 0.0)
                                    : Complex{};
                        }
                    }
                    autogui::fft_2d(tile, side, side, false);
                    const auto& spectrum = spectra[channel];
                    for (std::size_t i = 0; i < tile.size(); ++i) {
                        accumulator[i] += tile[i] * spectrum[i];
                    }
                }
                autogui::fft_2d(accumulator, side, side, true);
                const std::size_t span_x = std::min(step_x, columns - tx);
                const std::size_t span_y = std::min(step_y, rows - ty);
                for (std::size_t oy = 0; oy < span_y; ++oy) {
                    for (std::size_t ox = 0; ox < span_x; ++ox) {
                        const std::size_t x = tx + ox;
                        const std::size_t y = ty + oy;
                        double patch_variance = 0.0;
                        for (std::size_t channel = 0; channel < tpl.channels; ++channel) {
                            const std::uint64_t s = window(sums[channel], x, y);
                            const std::uint64_t q = window(squares[channel], x, y);
                            patch_variance += static_cast<double>(q * count - s * s) /
                                              static_cast<double>(count);
                        }
                        const double cross = accumulator[oy * side + ox].real();
                        const double approximate =
                            patch_variance > 1e-9 ? cross / std::sqrt(tpl.variance * patch_variance) : 0.0;
                        // FFT only proposes candidates; the direct score decides.
                        if (approximate + 1e-8 >= wanted) {
                            const double score = tpl.score_at(hay, needle, x, y);
                            if (score + 1e-12 >= wanted) {
                                local.push_back({Rect{static_cast<std::int32_t>(x),
                                                      static_cast<std::int32_t>(y),
                                                      static_cast<std::int32_t>(nw),
                                                      static_cast<std::int32_t>(nh)},
                                                 score});
                            }
                        }
                    }
                }
            }
        } catch (...) {
            const std::lock_guard<std::mutex> lock(mutex);
            if (!failure) {
                failure = std::current_exception();
            }
            abort.store(true);
        }
        {
            const std::lock_guard<std::mutex> lock(mutex);
            found.insert(found.end(), local.begin(), local.end());
        }
        finished.fetch_add(1);
    };

    const std::size_t workers = std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, 16);
    const std::size_t spawn = std::min(workers, tiles.size());
    {
        std::vector<std::jthread> pool;
        pool.reserve(spawn);
        for (std::size_t i = 0; i < spawn; ++i) {
            pool.emplace_back(work);
        }
        try {
            while (finished.load() < spawn) {
                if (check) {
                    check();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        } catch (...) {
            abort.store(true);
            throw; // the jthreads join while unwinding
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    return found;
}

[[nodiscard]] float iou(const Rect& a, const Rect& b) {
    const auto overlap = intersect(a, b);
    if (!overlap) {
        return 0.0F;
    }
    const float area_a =
        std::max(static_cast<float>(a.width) * static_cast<float>(a.height), 1.0F);
    const float area_b =
        std::max(static_cast<float>(b.width) * static_cast<float>(b.height), 1.0F);
    const float inter = static_cast<float>(overlap->width) * static_cast<float>(overlap->height);
    return inter / (area_a + area_b - inter);
}

std::vector<Rect> scan_exact(const Screenshot& haystack, const Screenshot& needle, bool grayscale,
                             const LocateCheck& check, bool stop_when_ambiguous) {
    const std::size_t hw = haystack.width();
    const std::size_t nw = needle.width();
    const std::size_t nh = needle.height();
    if (nw == 0 || nh == 0 || nw > hw || nh > haystack.height()) {
        return {};
    }
    const std::size_t channels = grayscale ? 1 : 3;
    // RGB already has the required layout. Only grayscale needs a new plane.
    const auto luma_plane = [](const Screenshot& image) {
        std::vector<std::uint8_t> out(image.pixels().size() / 3);
        for (std::size_t i = 0; i < out.size(); ++i) {
            out[i] = luma(&image.pixels()[i * 3]);
        }
        return out;
    };
    const auto gray_hay = grayscale ? luma_plane(haystack) : std::vector<std::uint8_t>{};
    const auto gray_needle = grayscale ? luma_plane(needle) : std::vector<std::uint8_t>{};
    const auto& hay_plane = grayscale ? gray_hay : haystack.pixels();
    const auto& needle_plane = grayscale ? gray_needle : needle.pixels();
    const auto key = [&](const std::vector<std::uint8_t>& p, std::size_t pixel) {
        std::uint32_t k = 0;
        for (std::size_t c = 0; c < channels; ++c) {
            k |= static_cast<std::uint32_t>(p[pixel * channels + c]) << (8 * c);
        }
        return k;
    };
    // The anchor is the needle's rarest pixel (first one on ties).
    std::map<std::uint32_t, std::size_t> frequencies;
    for (std::size_t i = 0; i < nw * nh; ++i) {
        ++frequencies[key(needle_plane, i)];
    }
    std::size_t anchor = 0;
    std::size_t rarest = frequencies[key(needle_plane, 0)];
    for (std::size_t i = 1; i < nw * nh; ++i) {
        const std::size_t count = frequencies[key(needle_plane, i)];
        if (count < rarest) {
            rarest = count;
            anchor = i;
        }
    }
    const std::size_t anchor_x = anchor % nw;
    const std::size_t anchor_y = anchor / nw;
    const std::uint32_t anchor_key = key(needle_plane, anchor);
    const std::size_t columns = hw - nw + 1;
    const std::size_t rows = haystack.height() - nh + 1;
    const std::size_t hay_stride = hw * channels;
    const std::size_t needle_stride = nw * channels;
    std::vector<Rect> hits;
    for (std::size_t y = 0; y < rows && (!stop_when_ambiguous || hits.size() < 2); ++y) {
        if (y % 16 == 0 && check) {
            check();
        }
        for (std::size_t x = 0; x < columns; ++x) {
            if (key(hay_plane, (y + anchor_y) * hw + x + anchor_x) != anchor_key) {
                continue;
            }
            bool same = true;
            for (std::size_t n = 0; n < nh && same; ++n) {
                const std::size_t ny = (anchor_y + n) % nh;
                same = std::equal(needle_plane.begin() + static_cast<std::ptrdiff_t>(ny * needle_stride),
                                  needle_plane.begin() + static_cast<std::ptrdiff_t>((ny + 1) * needle_stride),
                                  hay_plane.begin() +
                                      static_cast<std::ptrdiff_t>((y + ny) * hay_stride + x * channels));
            }
            if (!same) {
                continue;
            }
            const Rect hit{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y),
                           static_cast<std::int32_t>(nw), static_cast<std::int32_t>(nh)};
            // Exact hits have equal scores. The first survives in raster order,
            // so the first hit it does not suppress settles ambiguity.
            if (stop_when_ambiguous && !hits.empty() && iou(hits.front(), hit) > kOverlapThreshold) {
                continue;
            }
            hits.push_back(hit);
            if (stop_when_ambiguous && hits.size() == 2) {
                break;
            }
        }
    }
    if (!stop_when_ambiguous) {
        return suppress_overlap(std::move(hits), check);
    }
    if (!hits.empty() && check) {
        check();
    }
    return hits;
}

std::vector<Rect> locate_matches_reference(const Screenshot& haystack, const Screenshot& needle,
                                           bool grayscale, float threshold,
                                           const LocateCheck& check) {
    const Template tpl(needle, grayscale);
    const std::size_t columns = haystack.width() - needle.width() + 1;
    const std::size_t rows = haystack.height() - needle.height() + 1;
    std::vector<Candidate> found;
    if (tpl.flat && static_cast<std::uint64_t>(columns) * rows * needle.width() * needle.height() >
                        kDirectWorkload) {
        found = flat_candidates(haystack, needle, tpl, threshold, check);
    } else {
        for (std::size_t y = 0; y < rows; ++y) {
            if (check) {
                check();
            }
            for (std::size_t x = 0; x < columns; ++x) {
                const double score = tpl.score_at(haystack, needle, x, y);
                if (score + 1e-12 >= static_cast<double>(threshold)) {
                    found.push_back({Rect{static_cast<std::int32_t>(x),
                                          static_cast<std::int32_t>(y),
                                          static_cast<std::int32_t>(needle.width()),
                                          static_cast<std::int32_t>(needle.height())},
                                     score});
                }
            }
        }
    }
    return ranked(std::move(found), check);
}

std::vector<Rect> find_matches(const Screenshot& haystack, const Screenshot& needle,
                              std::optional<float> confidence, const LocateCheck& check,
                              bool stop_when_ambiguous) {
    if (needle.width() == 0 || needle.height() == 0 || haystack.width() == 0 ||
        haystack.height() == 0) {
        throw Error(ErrorCode::InvalidArgument, "image dimensions must be positive");
    }
    if (confidence && !(*confidence >= 0.0F && *confidence <= 1.0F)) {
        throw Error(ErrorCode::InvalidArgument, "confidence must be 0.0..=1.0");
    }
    if (check) {
        check();
    }
    if (needle.width() > haystack.width() || needle.height() > haystack.height()) {
        throw Error(ErrorCode::InvalidArgument, "needle larger than search region");
    }
    if (!confidence) {
        return scan_exact(haystack, needle, false, check, stop_when_ambiguous);
    }
    const std::uint64_t columns = haystack.width() - needle.width() + 1;
    const std::uint64_t rows = haystack.height() - needle.height() + 1;
    const std::uint64_t workload = columns * rows * needle.width() * needle.height() * 3;
    const Template tpl(needle, false);
    // Same strategy as confidence.rs: small searches use the direct scorer, flat
    // templates compare colour distance (prefix sums), the rest runs the tiled
    // FFT correlation. The SDK matcher is not used: it accepts flat templates
    // of a different colour, rejects confidence 0 and is several seconds slow on
    // a full-HD window.
    if (workload <= kDirectWorkload || tpl.flat) {
        return locate_matches_reference(haystack, needle, false, *confidence, check);
    }
    return ranked(fft_candidates(haystack, needle, tpl, *confidence, check), check);
}

} // namespace legacy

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

// ---------------------------------------------------------------------------
// Differential test: the optimized kernels against the legacy oracle on
// generated scenes. Every comparison is of the complete observable result:
// the ranked rectangles, or the error code and message.

std::string error_text(const Error& e) {
    return "error " + std::to_string(static_cast<int>(e.code())) + " " + e.what();
}

template <typename Fn> std::string outcome_of(Fn&& fn) {
    try {
        return hits_text(fn());
    } catch (const Error& e) {
        return error_text(e);
    }
}

// locate_target on a desktop showing `frame`, timeout 0.
std::string target_outcome(const Screenshot& frame, const Screenshot& needle,
                           std::optional<float> confidence) {
    FakeDesktop desktop;
    desktop.region = desktop.window =
        Rect{0, 0, static_cast<std::int32_t>(frame.width()), static_cast<std::int32_t>(frame.height())};
    desktop.frame = [&](int) { return frame; };
    const TargetProbe probe = desktop.probe();
    return outcome_of([&] {
        const TargetHit hit = locate_target(probe, needle, confidence, std::chrono::seconds{0}, no_check);
        return std::vector<Rect>{hit.found};
    });
}

// The decision of the v0.5.2 locate_target over legacy::find_matches.
std::string legacy_target_outcome(const Screenshot& frame, const Screenshot& needle,
                                  std::optional<float> confidence) {
    return outcome_of([&] {
        const auto matches = legacy::find_matches(frame, needle, confidence, no_check, true);
        if (matches.size() > 1) {
            throw Error(ErrorCode::InvalidArgument, "multiple image matches; use a more distinctive template");
        }
        if (matches.empty()) {
            throw Error(ErrorCode::ImageNotFound, "image not found");
        }
        return std::vector<Rect>{matches.front()};
    });
}

using Rng = std::mt19937;

int uniform(Rng& rng, int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); }

std::uint8_t clamp_byte(int v) { return static_cast<std::uint8_t>(std::clamp(v, 0, 255)); }

Rgb random_color(Rng& rng) {
    return Rgb{clamp_byte(uniform(rng, 0, 255)), clamp_byte(uniform(rng, 0, 255)),
               clamp_byte(uniform(rng, 0, 255))};
}

// Flat panels, frames and short strokes in a few colours: low-variance
// windows, flat windows and many equal scores.
Screenshot ui_scene(Rng& rng, std::uint32_t w, std::uint32_t h) {
    Screenshot s = Screenshot::solid(w, h, uniform(rng, 0, 1) == 0 ? Rgb{236, 236, 236} : random_color(rng));
    const std::array<Rgb, 4> palette{random_color(rng), random_color(rng), Rgb{20, 20, 20},
                                     Rgb{255, 255, 255}};
    const int iw = static_cast<int>(w);
    const int ih = static_cast<int>(h);
    const int rects = uniform(rng, 1, 14);
    for (int r = 0; r < rects; ++r) {
        const int x0 = uniform(rng, 0, iw - 1);
        const int y0 = uniform(rng, 0, ih - 1);
        const int rw = uniform(rng, 1, iw / 3 + 1);
        const int rh = uniform(rng, 1, ih / 3 + 1);
        const Rgb color = palette[static_cast<std::size_t>(uniform(rng, 0, 3))];
        for (int y = y0; y < std::min(ih, y0 + rh); ++y) {
            for (int x = x0; x < std::min(iw, x0 + rw); ++x) {
                s.set_pixel(x, y, color);
            }
        }
    }
    const int strokes = uniform(rng, 0, iw * ih / 150);
    for (int i = 0; i < strokes; ++i) {
        int x = uniform(rng, 0, iw - 1);
        int y = uniform(rng, 0, ih - 1);
        const bool across = uniform(rng, 0, 1) == 0;
        const Rgb color = palette[static_cast<std::size_t>(uniform(rng, 0, 3))];
        for (int k = uniform(rng, 1, 6); k > 0 && x < iw && y < ih; --k) {
            s.set_pixel(x, y, color);
            (across ? x : y) += 1;
        }
    }
    return s;
}

// Smooth ramps with a little noise: windows of small, nearly equal variance.
Screenshot gradient_scene(Rng& rng, std::uint32_t w, std::uint32_t h) {
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(w) * h * 3);
    int base[3];
    int ax[3];
    int ay[3];
    for (int c = 0; c < 3; ++c) {
        base[c] = uniform(rng, 0, 255);
        ax[c] = uniform(rng, -3, 3);
        ay[c] = uniform(rng, -3, 3);
    }
    const int amplitude = uniform(rng, 0, 3);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            for (int c = 0; c < 3; ++c) {
                const int ramp = (base[c] + ax[c] * static_cast<int>(x) / 4 + ay[c] * static_cast<int>(y) / 4) & 511;
                const int folded = ramp > 255 ? 511 - ramp : ramp;
                pixels[(static_cast<std::size_t>(y) * w + x) * 3 + static_cast<std::size_t>(c)] =
                    clamp_byte(folded + uniform(rng, -amplitude, amplitude));
            }
        }
    }
    return Screenshot(w, h, std::move(pixels));
}

Screenshot random_scene(Rng& rng, std::uint32_t w, std::uint32_t h) {
    switch (uniform(rng, 0, 4)) {
    case 0:
        return noise(w, h, static_cast<std::uint32_t>(rng()) | 1U, 255);
    case 1: // few levels: ties and flat windows
        return noise(w, h, static_cast<std::uint32_t>(rng()) | 1U, static_cast<std::uint32_t>(uniform(rng, 2, 6)));
    case 2:
    case 3:
        return ui_scene(rng, w, h);
    default:
        return gradient_scene(rng, w, h);
    }
}

void perturb(Rng& rng, Screenshot& image, int pixels, int amplitude) {
    for (int i = 0; i < pixels; ++i) {
        const int x = uniform(rng, 0, static_cast<int>(image.width()) - 1);
        const int y = uniform(rng, 0, static_cast<int>(image.height()) - 1);
        const Rgb c = image.get_pixel(x, y);
        image.set_pixel(x, y,
                        Rgb{clamp_byte(c.r + uniform(rng, -amplitude, amplitude)),
                            clamp_byte(c.g + uniform(rng, -amplitude, amplitude)),
                            clamp_byte(c.b + uniform(rng, -amplitude, amplitude))});
    }
}

// Largest |FFT correlation - direct covariance| / (255 sum|a|) over the first
// tile of the legacy tiled FFT search: the rounding error that FftProposals
// assumes stays far below 1e-6.
double fft_error_ratio(const Screenshot& hay, const Screenshot& needle) {
    using Complex = std::complex<double>;
    const legacy::Template tpl(needle, false);
    if (tpl.flat) {
        return 0.0;
    }
    const std::size_t hw = hay.width();
    const std::size_t hh = hay.height();
    const std::size_t nw = needle.width();
    const std::size_t nh = needle.height();
    std::size_t side = autogui::next_pow2(std::max<std::size_t>(256, 2 * std::max(nw, nh)));
    side = std::min(side, autogui::next_pow2(std::max<std::size_t>(hw, hh)));
    std::vector<Complex> accumulator(side * side);
    double magnitude = 0.0;
    for (std::size_t c = 0; c < 3; ++c) {
        std::vector<Complex> spectrum(side * side);
        for (std::size_t i = 0; i < nw * nh; ++i) {
            spectrum[(i / nw) * side + i % nw] = Complex(tpl.centered[c][i], 0.0);
            magnitude += std::fabs(tpl.centered[c][i]);
        }
        autogui::fft_2d(spectrum, side, side, false);
        std::vector<Complex> tile(side * side);
        for (std::size_t y = 0; y < std::min(side, hh); ++y) {
            for (std::size_t x = 0; x < std::min(side, hw); ++x) {
                tile[y * side + x] = Complex(hay.pixels()[(y * hw + x) * 3 + c], 0.0);
            }
        }
        autogui::fft_2d(tile, side, side, false);
        for (std::size_t i = 0; i < tile.size(); ++i) {
            accumulator[i] += tile[i] * std::conj(spectrum[i]);
        }
    }
    autogui::fft_2d(accumulator, side, side, true);
    const std::size_t span_x = std::min(side - nw + 1, hw - nw + 1);
    const std::size_t span_y = std::min(side - nh + 1, hh - nh + 1);
    const std::size_t step = std::max<std::size_t>(1, span_x * span_y / 1500);
    double worst = 0.0;
    for (std::size_t k = 0; k < span_x * span_y; k += step) {
        const std::size_t ox = k % span_x;
        const std::size_t oy = k / span_x;
        long double direct = 0.0L;
        for (std::size_t c = 0; c < 3; ++c) {
            for (std::size_t i = 0; i < nw * nh; ++i) {
                const std::size_t p = ((oy + i / nw) * hw + ox + i % nw) * 3 + c;
                direct += (static_cast<long double>(hay.pixels()[p]) - tpl.means[c]) * tpl.centered[c][i];
            }
        }
        worst = std::max(worst, static_cast<double>(std::fabs(accumulator[oy * side + ox].real() -
                                                              static_cast<double>(direct))) /
                                    (255.0 * magnitude));
    }
    return worst;
}

struct DifferentialStats {
    int cases{0};
    int comparisons{0};
    int fft_cases{0};
    double fft_error{0.0};
};

void compare_outcomes(DifferentialStats& stats, const std::string& label, const std::string& got,
                      const std::string& want) {
    ++stats.comparisons;
    check_impl(got == want, label.c_str(), __FILE__, __LINE__);
    if (got != want) {
        std::cerr << "   new:    " << got.substr(0, 300) << "\n   legacy: " << want.substr(0, 300) << "\n";
    }
}

// The float thresholds that straddle a score: the largest at or below it and
// the next one up (within 0..1).
std::vector<float> thresholds_around(double score) {
    std::vector<float> out;
    if (!(score >= 0.0 && score <= 1.0)) {
        return out;
    }
    float below = static_cast<float>(score);
    if (static_cast<double>(below) > score) {
        below = std::nextafter(below, -1.0F);
    }
    out.push_back(below);
    const float above = std::nextafter(below, 2.0F);
    if (above <= 1.0F) {
        out.push_back(above);
    }
    return out;
}

// Runs every public kernel on one scene and compares it with the oracle.
// `direct_limit` caps the window * template work of the (slow) legacy direct
// scorer; larger scenes compare the confidence path against the legacy FFT
// search only.
void differential_case(DifferentialStats& stats, const std::string& name, const Screenshot& hay,
                       const Screenshot& needle, std::vector<float> thresholds,
                       std::optional<std::pair<std::size_t, std::size_t>> probe_at,
                       std::uint64_t direct_limit) {
    ++stats.cases;
    const bool fits = needle.width() <= hay.width() && needle.height() <= hay.height();
    compare_outcomes(stats, name + " exact", outcome_of([&] { return locate_exact(hay, needle, false, no_check); }),
                     outcome_of([&] { return legacy::scan_exact(hay, needle, false, no_check, false); }));
    compare_outcomes(stats, name + " exact gray",
                     outcome_of([&] { return locate_exact(hay, needle, true, no_check); }),
                     outcome_of([&] { return legacy::scan_exact(hay, needle, true, no_check, false); }));
    compare_outcomes(stats, name + " target exact", target_outcome(hay, needle, std::nullopt),
                     legacy_target_outcome(hay, needle, std::nullopt));
    std::vector<float> gray_thresholds = thresholds;
    if (fits && probe_at) {
        const auto [px, py] = *probe_at;
        for (const float t : thresholds_around(legacy::Template(needle, false).score_at(hay, needle, px, py))) {
            thresholds.push_back(t);
        }
        for (const float t : thresholds_around(legacy::Template(needle, true).score_at(hay, needle, px, py))) {
            gray_thresholds.push_back(t);
        }
    }
    const std::uint64_t direct_work =
        fits ? static_cast<std::uint64_t>(hay.width() - needle.width() + 1) * (hay.height() - needle.height() + 1) *
                   needle.width() * needle.height()
             : 0;
    for (const float t : thresholds) {
        const std::string at = " @" + std::to_string(t);
        compare_outcomes(stats, name + " confidence" + at,
                         outcome_of([&] { return locate_matches(hay, needle, t, no_check); }),
                         outcome_of([&] { return legacy::find_matches(hay, needle, t, no_check, false); }));
        compare_outcomes(stats, name + " target" + at, target_outcome(hay, needle, t),
                         legacy_target_outcome(hay, needle, t));
        if (fits && direct_work * 3 <= direct_limit) {
            compare_outcomes(
                stats, name + " reference" + at,
                outcome_of([&] { return locate_matches_reference(hay, needle, false, t, no_check); }),
                outcome_of([&] { return legacy::locate_matches_reference(hay, needle, false, t, no_check); }));
        }
    }
    if (fits && direct_work <= direct_limit) {
        for (const float t : gray_thresholds) {
            const std::string at = " @" + std::to_string(t);
            compare_outcomes(
                stats, name + " reference gray" + at,
                outcome_of([&] { return locate_matches_reference(hay, needle, true, t, no_check); }),
                outcome_of([&] { return legacy::locate_matches_reference(hay, needle, true, t, no_check); }));
        }
    }
    if (fits && direct_work * 3 > 2'000'000 && !legacy::Template(needle, false).flat) {
        ++stats.fft_cases;
        stats.fft_error = std::max(stats.fft_error, fft_error_ratio(hay, needle));
    }
}

void random_differential_case(DifferentialStats& stats, Rng& rng, int index, std::uint32_t max_width,
                              std::uint32_t max_height, std::uint64_t direct_limit) {
    const auto w = static_cast<std::uint32_t>(uniform(rng, 8, static_cast<int>(max_width)));
    const auto h = static_cast<std::uint32_t>(uniform(rng, 8, static_cast<int>(max_height)));
    Screenshot hay = random_scene(rng, w, h);
    const int nw = uniform(rng, 1, std::min(64, static_cast<int>(w)));
    const int nh = uniform(rng, 1, std::min(48, static_cast<int>(h)));
    const int columns = static_cast<int>(w) - nw + 1;
    const int rows = static_cast<int>(h) - nh + 1;
    // Where the template comes from: anywhere, or at an edge.
    int x = uniform(rng, 0, columns - 1);
    int y = uniform(rng, 0, rows - 1);
    if (uniform(rng, 0, 3) == 0) {
        x = uniform(rng, 0, 1) == 0 ? 0 : columns - 1;
        y = uniform(rng, 0, 1) == 0 ? 0 : rows - 1;
    }
    Screenshot needle = hay.region(Rect{x, y, nw, nh});
    std::string kind;
    switch (uniform(rng, 0, 6)) {
    case 0:
        kind = "copy";
        break;
    case 1: // equal copies elsewhere: ties broken by position
        kind = "ties";
        for (int copies = uniform(rng, 1, 4); copies > 0; --copies) {
            plant(hay, needle, uniform(rng, 0, columns - 1), uniform(rng, 0, rows - 1));
        }
        plant(hay, needle, x, y);
        break;
    case 2:
    case 3: // a near copy: scores just under 1 around the source
        kind = "near";
        perturb(rng, needle, uniform(rng, 1, nw * nh / 4 + 1), uniform(rng, 1, 40));
        break;
    case 4: // absent
        kind = "absent";
        needle = random_scene(rng, static_cast<std::uint32_t>(nw), static_cast<std::uint32_t>(nh));
        break;
    case 5: // flat
        kind = "flat";
        needle = Screenshot::solid(static_cast<std::uint32_t>(nw), static_cast<std::uint32_t>(nh),
                                   uniform(rng, 0, 1) == 0 ? hay.get_pixel(x, y) : random_color(rng));
        break;
    default: // planted near copy in a different scene
        kind = "planted";
        perturb(rng, needle, uniform(rng, 0, 3), uniform(rng, 1, 8));
        hay = random_scene(rng, w, h);
        plant(hay, needle, x, y);
        break;
    }
    static constexpr std::array<float, 9> kFixed{0.0F, 0.3F, 0.5F, 0.7F, 0.8F, 0.9F, 0.95F, 0.99F, 1.0F};
    std::vector<float> thresholds;
    for (int k = uniform(rng, 1, 3); k > 0; --k) {
        thresholds.push_back(kFixed[static_cast<std::size_t>(uniform(rng, 0, static_cast<int>(kFixed.size()) - 1))]);
    }
    const std::string name = "random#" + std::to_string(index) + " " + kind + " " + std::to_string(w) + "x" +
                             std::to_string(h) + " needle " + std::to_string(nw) + "x" + std::to_string(nh);
    differential_case(stats, name, hay, needle, thresholds,
                      std::pair<std::size_t, std::size_t>{static_cast<std::size_t>(x), static_cast<std::size_t>(y)},
                      direct_limit);
}

void test_kernels_match_legacy(int random_cases, std::uint32_t seed, bool large) {
    DifferentialStats stats;
    Rng rng(seed);
    const std::uint64_t direct_limit = large ? 400'000'000 : 20'000'000;
    // Fixed scenes: the benchmark fixtures, the template-size limit of the
    // exact search and the fallback above it, and searches over budget.
    {
        auto dialog = noise(640, 360, 53, 255);
        const auto button = noise(20, 16, 71, 255);
        plant(dialog, button, 480, 280);
        differential_case(stats, "benchmark dialog", dialog, button, {0.0F, 0.3F, 0.5F, 0.8F, 0.95F, 0.99F, 1.0F},
                          std::pair<std::size_t, std::size_t>{480, 280}, direct_limit);
        Screenshot near = button;
        perturb(rng, near, 30, 25);
        differential_case(stats, "benchmark dialog near", dialog, near, {0.5F, 0.8F, 0.9F, 0.95F},
                          std::pair<std::size_t, std::size_t>{480, 280}, direct_limit);
        differential_case(stats, "benchmark dialog absent", dialog, noise(20, 16, 5, 255), {0.3F, 0.5F, 0.95F},
                          std::nullopt, direct_limit);
        auto ui = ui_scene(rng, 640, 360);
        const auto control = ui.region(Rect{300, 200, 40, 22});
        differential_case(stats, "ui control", ui, control, {0.5F, 0.8F, 0.9F, 0.95F, 0.99F, 1.0F},
                          std::pair<std::size_t, std::size_t>{300, 200}, direct_limit);
    }
    {
        Screenshot hay = noise(300, 290, 61, 255);
        const Screenshot at_limit = hay.region(Rect{20, 25, 256, 256}); // 65536 pixels: exact search
        differential_case(stats, "template at size limit", hay, at_limit, {0.5F, 0.95F, 1.0F},
                          std::pair<std::size_t, std::size_t>{20, 25}, direct_limit);
        const Screenshot over = hay.region(Rect{20, 25, 257, 256}); // FFT search or direct loop
        differential_case(stats, "template over size limit", hay, over, {0.5F, 0.95F, 1.0F},
                          std::pair<std::size_t, std::size_t>{20, 25}, direct_limit);
    }
    if (large) {
        auto desktop = noise(1920, 1080, 73, 255);
        const auto icon = noise(36, 28, 13, 255);
        plant(desktop, icon, 1450, 850);
        differential_case(stats, "full-HD icon", desktop, icon, {0.3F, 0.8F, 0.95F, 1.0F},
                          std::pair<std::size_t, std::size_t>{1450, 850}, direct_limit);
        auto screen = ui_scene(rng, 1920, 1080);
        const auto widget = screen.region(Rect{900, 500, 48, 30});
        differential_case(stats, "full-HD ui widget", screen, widget, {0.5F, 0.9F, 0.99F},
                          std::pair<std::size_t, std::size_t>{900, 500}, direct_limit);
    }
    for (int i = 0; i < random_cases; ++i) {
        const bool big = large && i % 10 == 0;
        random_differential_case(stats, rng, i, big ? 1280 : 320, big ? 720 : 220, direct_limit);
    }
    std::cout << "differential cases: " << stats.cases << ", comparisons: " << stats.comparisons
              << ", FFT-path cases: " << stats.fft_cases << ", max FFT error / (255 sum|a|): " << stats.fft_error
              << '\n';
    // FftProposals treats FFT rounding below 1e-6 * 255 sum|a| as certain.
    CHECK(stats.fft_error < 1e-9);
}

// The search threads: an interrupted search leaves them usable, and
// concurrent searches (one leases the helpers) agree with the oracle.
void test_search_threads() {
    auto dialog = noise(640, 360, 53, 255);
    const auto button = noise(20, 16, 71, 255);
    plant(dialog, button, 480, 280);
    const std::string want = outcome_of([&] { return legacy::find_matches(dialog, button, 0.95F, no_check, false); });
    for (int stop_at = 1; stop_at <= 3; ++stop_at) {
        int calls = 0;
        const Thrown thrown = catch_error([&] {
            (void)locate_matches(dialog, button, 0.95F, [&] {
                if (++calls == stop_at) {
                    throw Error(ErrorCode::FailSafe, "fail-safe");
                }
            });
        });
        CHECK(thrown.threw && thrown.code == ErrorCode::FailSafe);
        CHECK(outcome_of([&] { return locate_matches(dialog, button, 0.95F, no_check); }) == want);
    }
    std::vector<std::string> got(6);
    {
        std::vector<std::jthread> threads;
        for (std::size_t i = 0; i < got.size(); ++i) {
            threads.emplace_back([&, i] {
                got[i] = outcome_of([&] { return locate_matches(dialog, button, 0.95F, no_check); });
            });
        }
    }
    for (const auto& g : got) {
        CHECK(g == want);
    }
}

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

    // Kernels alone (no capture copy): the optimized kernel and the v0.5.2
    // oracle, alternating sample by sample in this process, same results.
    const auto stats = [](std::vector<double> t) {
        std::sort(t.begin(), t.end());
        return std::pair<double, double>{t[t.size() / 2], t[(t.size() * 95 + 99) / 100 - 1]};
    };
    const auto paired = [&](std::string_view name, const std::function<std::string()>& fresh,
                            const std::function<std::string()>& old) {
        std::vector<double> fresh_times;
        std::vector<double> old_times;
        for (std::size_t i = 0; i < warmups + samples; ++i) {
            std::string results[2];
            for (std::size_t k = 0; k < 2; ++k) {
                const bool run_old = (i + k) % 2 == 1;
                const auto start = Clock::now();
                results[run_old ? 1 : 0] = run_old ? old() : fresh();
                const std::chrono::duration<double, std::milli> elapsed = Clock::now() - start;
                if (i >= warmups) {
                    (run_old ? old_times : fresh_times).push_back(elapsed.count());
                }
            }
            check_impl(results[0] == results[1], (std::string(name) + " same result").c_str(), __FILE__, __LINE__);
        }
        const auto [fresh_median, fresh_p95] = stats(fresh_times);
        const auto [old_median, old_p95] = stats(old_times);
        std::cout << "kernel_" << name << " samples=" << fresh_times.size() << " median_ms=" << fresh_median
                  << " p95_ms=" << fresh_p95 << " legacy_median_ms=" << old_median
                  << " legacy_p95_ms=" << old_p95 << " speedup=" << old_median / fresh_median << '\n';
    };
    const auto confidence_pair = [&](std::string_view name, const Screenshot& hay, const Screenshot& needle,
                                     float confidence) {
        paired(
            name, [&] { return outcome_of([&] { return locate_matches(hay, needle, confidence, no_check); }); },
            [&] { return outcome_of([&] { return legacy::find_matches(hay, needle, confidence, no_check, false); }); });
    };
    const auto exact_pair = [&](std::string_view name, const Screenshot& hay, const Screenshot& needle) {
        paired(
            name, [&] { return outcome_of([&] { return locate_exact(hay, needle, false, no_check); }); },
            [&] { return outcome_of([&] { return legacy::scan_exact(hay, needle, false, no_check, false); }); });
    };
    confidence_pair("confidence_640x360_button_0.95", dialog, button, 0.95F);
    confidence_pair("confidence_640x360_button_0.80", dialog, button, 0.8F);
    confidence_pair("confidence_640x360_button_0.50", dialog, button, 0.5F);
    Screenshot worn = button;
    Rng rng(7);
    perturb(rng, worn, 40, 30);
    confidence_pair("confidence_640x360_worn_button_0.90", dialog, worn, 0.9F);
    auto ui = ui_scene(rng, 640, 360);
    confidence_pair("confidence_640x360_ui_control_0.95", ui, ui.region(Rect{300, 200, 40, 22}), 0.95F);
    confidence_pair("confidence_1920x1080_icon_0.95", desktop, icon, 0.95F);
    exact_pair("exact_1920x1080_unique_icon", desktop, icon);
    exact_pair("exact_1920x1080_absent_icon", noise(1920, 1080, 73, 255), icon);
    // The floor of the locate_target cases above: one copy of the frame.
    std::vector<double> copies;
    for (std::size_t i = 0; i < warmups + samples; ++i) {
        const auto start = Clock::now();
        const Screenshot copy = desktop;
        const std::chrono::duration<double, std::milli> elapsed = Clock::now() - start;
        CHECK(copy.width() == 1920);
        if (i >= warmups) {
            copies.push_back(elapsed.count());
        }
    }
    const auto [copy_median, copy_p95] = stats(copies);
    std::cout << "frame_copy_1920x1080 samples=" << copies.size() << " median_ms=" << copy_median
              << " p95_ms=" << copy_p95 << '\n';
    // wait_change compares each poll (every 100 ms) with the SDK's diff_frames.
    std::vector<double> diffs;
    const Screenshot other = noise(1920, 1080, 74, 255);
    for (std::size_t i = 0; i < warmups + samples; ++i) {
        const auto start = Clock::now();
        const auto diff = autogui::diff_frames(desktop, other, 8);
        const std::chrono::duration<double, std::milli> elapsed = Clock::now() - start;
        CHECK(diff.ratio > 0.0);
        if (i >= warmups) {
            diffs.push_back(elapsed.count());
        }
    }
    const auto [diff_median, diff_p95] = stats(diffs);
    std::cout << "sdk_diff_frames_1920x1080 samples=" << diffs.size() << " median_ms=" << diff_median
              << " p95_ms=" << diff_p95 << '\n';
    // Capture's BGRA to RGB conversion of a full-HD frame (display.cpp).
    std::vector<std::uint8_t> bgra(1920U * 1080U * 4U);
    for (std::size_t i = 0; i < bgra.size(); ++i) {
        bgra[i] = static_cast<std::uint8_t>(i * 2654435761U >> 13);
    }
    std::vector<std::uint8_t> rgb(1920U * 1080U * 3U);
    std::vector<double> converts;
    std::vector<double> scalar_converts;
    for (std::size_t i = 0; i < warmups + samples; ++i) {
        auto start = Clock::now();
        bgra_to_rgb(bgra.data(), 1920U * 1080U, rgb.data());
        CHECK(rgb[3] == bgra[6] && rgb.back() == bgra[bgra.size() - 4]);
        std::chrono::duration<double, std::milli> elapsed = Clock::now() - start;
        if (i >= warmups) {
            converts.push_back(elapsed.count());
        }
        rgb[3] = static_cast<std::uint8_t>(~rgb[3]);
        // The 0.5.2 loop.
        start = Clock::now();
        for (std::size_t p = 0, o = 0; p < bgra.size(); p += 4, o += 3) {
            rgb[o] = bgra[p + 2];
            rgb[o + 1] = bgra[p + 1];
            rgb[o + 2] = bgra[p];
        }
        elapsed = Clock::now() - start;
        CHECK(rgb[3] == bgra[6]);
        rgb[3] = static_cast<std::uint8_t>(~rgb[3]);
        if (i >= warmups) {
            scalar_converts.push_back(elapsed.count());
        }
    }
    const auto [convert_median, convert_p95] = stats(converts);
    const auto [scalar_median, scalar_p95] = stats(scalar_converts);
    std::cout << "bgra_to_rgb_1920x1080 samples=" << converts.size() << " median_ms=" << convert_median
              << " p95_ms=" << convert_p95 << " legacy_median_ms=" << scalar_median
              << " legacy_p95_ms=" << scalar_p95 << '\n';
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

// Chunk CRCs (table-driven in image_file.cpp) against the bitwise reference
// crc32 above: a private ancillary chunk of every length 0..300 and a few
// long ones passes with its CRC and fails with any single flipped bit.
void test_png_chunk_crcs() {
    const Screenshot base = noise(23, 17, 5, 255);
    const std::vector<std::uint8_t> png = make_png(23, 17, 2, 8, base.pixels(), 23 * 3);
    constexpr std::size_t kAfterHeader = 8 + 25; // signature + IHDR chunk
    std::mt19937 rng(11);
    std::vector<std::size_t> lengths;
    for (std::size_t n = 0; n <= 300; ++n) {
        lengths.push_back(n);
    }
    lengths.insert(lengths.end(), {1023, 4096, 65537, 1'000'003});
    int failures = 0;
    for (const std::size_t length : lengths) {
        std::vector<std::uint8_t> data(length);
        for (auto& b : data) {
            b = static_cast<std::uint8_t>(rng());
        }
        std::vector<std::uint8_t> extra;
        chunk(extra, "prVt", data);
        std::vector<std::uint8_t> file(png.begin(), png.begin() + kAfterHeader);
        file.insert(file.end(), extra.begin(), extra.end());
        file.insert(file.end(), png.begin() + kAfterHeader, png.end());
        bool ok = catch_error([&] { CHECK(decode_image_bytes(file) == base); }).threw == false;
        // Flip one bit of the type, data or stored CRC.
        const std::size_t span = 4 + length + 4;
        const std::size_t at = kAfterHeader + 4 + static_cast<std::size_t>(rng() % span);
        file[at] ^= static_cast<std::uint8_t>(1U << (rng() % 8));
        const Thrown corrupt = catch_error([&] { (void)decode_image_bytes(file); });
        const bool type_changed = at < kAfterHeader + 8;
        ok = ok && corrupt.threw && corrupt.code == ErrorCode::Screenshot &&
             (type_changed ? corrupt.message.rfind("CRC error in PNG chunk ", 0) == 0
                           : corrupt.message == "CRC error in PNG chunk prVt");
        failures += ok ? 0 : 1;
    }
    CHECK(failures == 0);
    // The IDAT CRC of a larger image (about 180 kB).
    const Screenshot large = noise(300, 200, 9, 255);
    CHECK(decode_image_bytes(make_png(300, 200, 2, 8, large.pixels(), 300 * 3)) == large);
}

// bgra_to_rgb (SSSE3) against a scalar loop for every length 0..64 and
// unaligned buffers, and load_image_file's block reads at block boundaries.
void test_pixel_conversion_and_file_reads() {
    std::mt19937 rng(5);
    int mismatches = 0;
    for (std::size_t pixels = 0; pixels <= 64 + 3; ++pixels) {
        for (std::size_t offset = 0; offset < 3; ++offset) {
            std::vector<std::uint8_t> bgra(offset + pixels * 4 + 16);
            for (auto& b : bgra) {
                b = static_cast<std::uint8_t>(rng());
            }
            std::vector<std::uint8_t> got(offset + pixels * 3 + 16, 0xA5);
            std::vector<std::uint8_t> want = got;
            bgra_to_rgb(bgra.data() + offset, pixels, got.data() + offset);
            for (std::size_t i = 0; i < pixels; ++i) {
                want[offset + 3 * i] = bgra[offset + 4 * i + 2];
                want[offset + 3 * i + 1] = bgra[offset + 4 * i + 1];
                want[offset + 3 * i + 2] = bgra[offset + 4 * i];
            }
            mismatches += got == want ? 0 : 1; // includes the bytes past the end
        }
    }
    CHECK(mismatches == 0);
    // PNG files around the 64 KiB read block: a trailing private chunk pads
    // the file to exactly 65535, 65536, 65537 and 131072 bytes.
    const Screenshot base = noise(23, 17, 5, 255);
    const std::vector<std::uint8_t> png = make_png(23, 17, 2, 8, base.pixels(), 23 * 3);
    const std::size_t iend = png.size() - 12;
    for (const std::size_t total : {std::size_t{65535}, std::size_t{65536}, std::size_t{65537}, std::size_t{131072}}) {
        std::vector<std::uint8_t> file(png.begin(), png.begin() + static_cast<std::ptrdiff_t>(iend));
        chunk(file, "prVt", std::vector<std::uint8_t>(total - png.size() - 12, 7));
        file.insert(file.end(), png.begin() + static_cast<std::ptrdiff_t>(iend), png.end());
        CHECK(file.size() == total);
        const std::filesystem::path path = temp_dir() / ("block" + std::to_string(total) + ".png");
        write_file(path, file);
        CHECK(load_image_file(path) == base);
    }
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
    // --differential CASES SEED: a longer differential run with full-HD scenes.
    if (argc == 4 && std::string_view(argv[1]) == "--differential") {
        test_kernels_match_legacy(std::atoi(argv[2]), static_cast<std::uint32_t>(std::strtoul(argv[3], nullptr, 10)),
                                  true);
        std::cout << g_checks << " checks, " << g_failures << " failures\n";
        return g_failures == 0 ? 0 : 1;
    }
    test_exact_basics();
    test_needle_larger_and_invalid_images();
    test_search_can_be_interrupted();
    test_confidence_regressions();
    test_fft_order_region_and_low_contrast();
    test_tiled_fft_matches_direct_scorer();
    test_suppress_overlap();
    test_matches_rust_oracle();
    test_kernels_match_legacy(80, 20261211U, false);
    test_search_threads();
    test_locate_target();
    test_exact_target_matches_full_raster_search();
    test_argument_decoding();
    test_search_plan();
    test_template_paths();
    test_locate_result_shape();
    test_image_decoding();
    test_png_chunk_crcs();
    test_pixel_conversion_and_file_reads();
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
