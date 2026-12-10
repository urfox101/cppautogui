#include "locate_tools.hpp"

#include "args_decode.hpp"
#include "image_file.hpp"
#include "session.hpp"

#include <autogui/fft_locate.hpp>
#include <autogui/locate.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <complex>
#include <cstdint>
#include <exception>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace cppautogui::native::parity {

namespace {

using autogui::Error;
using autogui::ErrorCode;
using autogui::Rect;
using autogui::Screenshot;

// Searches up to this many window evaluations use the exact direct scorer, as
// in rsautogui (confidence.rs `workload <= 2_000_000`).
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

[[nodiscard]] std::int32_t floor_div(std::int32_t a, std::int32_t b) noexcept {
    std::int32_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) {
        --q;
    }
    return q;
}

[[nodiscard]] std::string os_error_text(DWORD code) {
    char* buffer = nullptr;
    const DWORD length = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<LPSTR>(&buffer), 0, nullptr);
    std::string text = length != 0 ? std::string(buffer, length) : "Unknown error";
    if (buffer != nullptr) {
        LocalFree(buffer);
    }
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) {
        text.pop_back();
    }
    return text + " (os error " + std::to_string(code) + ")";
}

} // namespace

SearchArgs parse_search_args(const nlohmann::json& arguments) {
    using args::Kind;
    const nlohmann::json v = args::decode(arguments, "Search",
                                          {{"target", Kind::String, true},
                                           {"display", Kind::String, false},
                                           {"template", Kind::String, true},
                                           {"confidence", Kind::Number, false},
                                           {"exact", Kind::Bool, false},
                                           {"timeout", Kind::Number, false},
                                           {"scale", Kind::Number, false}});
    SearchArgs out;
    out.target = v.at("target").get<std::string>();
    out.template_path = v.at("template").get<std::string>();
    if (v.contains("display")) {
        out.display = v.at("display").get<std::string>();
    }
    if (v.contains("confidence")) {
        out.confidence = v.at("confidence").get<double>();
    }
    if (v.contains("exact")) {
        out.exact = v.at("exact").get<bool>();
    }
    if (v.contains("timeout")) {
        out.timeout = v.at("timeout").get<double>();
    }
    if (v.contains("scale")) {
        out.scale = v.at("scale").get<double>();
    }
    return out;
}

SearchPlan plan_search(const SearchArgs& args) {
    SearchPlan plan;
    plan.timeout_seconds = args.timeout.value_or(kDefaultTimeoutSeconds);
    if (!(plan.timeout_seconds >= 0.0 && plan.timeout_seconds <= 30.0)) {
        throw Error(ErrorCode::InvalidArgument, "timeout must be 0..30 seconds");
    }
    if (args.exact.value_or(false)) {
        if (args.confidence) {
            throw Error(ErrorCode::InvalidArgument, "exact and confidence cannot be combined");
        }
    } else {
        const double value = args.confidence.value_or(kDefaultConfidence);
        if (!(value >= 0.0 && value <= 1.0)) {
            throw Error(ErrorCode::InvalidArgument, "confidence must be 0..1");
        }
        plan.confidence = static_cast<float>(value);
    }
    plan.scale = args.scale.value_or(1.0);
    return plan;
}

bool is_absolute_windows_path(std::string_view path) noexcept {
    const auto separator = [](char c) { return c == '\\' || c == '/'; };
    // "C:\..." or "C:/..." (a bare "C:file" is drive-relative).
    if (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':' &&
        separator(path[2])) {
        return true;
    }
    // "\\server\share\...", "\\?\...", "\\.\..." (any prefix plus a root).
    if (path.size() >= 2 && separator(path[0]) && separator(path[1])) {
        if (path.size() >= 4 && (path[2] == '?' || path[2] == '.') && separator(path[3])) {
            return true;
        }
        const std::size_t server_end = path.find_first_of("\\/", 2);
        if (server_end == std::string_view::npos || server_end == 2) {
            return false;
        }
        const std::size_t share_end = path.find_first_of("\\/", server_end + 1);
        return share_end != std::string_view::npos && share_end != server_end + 1;
    }
    return false;
}

std::filesystem::path template_file(const std::string& utf8) {
    const std::u8string wide(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size());
    const std::filesystem::path path(wide);
    if (!is_absolute_windows_path(utf8)) {
        throw Error(ErrorCode::InvalidArgument, "template must be an absolute local image path");
    }
    return path;
}

void check_template_file_size(const std::filesystem::path& path) {
    // Win32 attributes give the real OS error code (std::filesystem reports a
    // generic errno), like Rust's fs::metadata.
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) == 0) {
        throw Error(ErrorCode::Io, os_error_text(GetLastError()));
    }
    const std::uintmax_t size = (static_cast<std::uintmax_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    if (size > kMaxTemplateBytes) {
        throw Error(ErrorCode::InvalidArgument, "template file exceeds 32 MiB");
    }
}

void check_template_pixels(const Screenshot& image) {
    if (static_cast<std::uint64_t>(image.width()) * image.height() > kMaxTemplatePixels) {
        throw Error(ErrorCode::InvalidArgument, "template exceeds 4 megapixels");
    }
}

std::optional<Rect> intersect(const Rect& a, const Rect& b) {
    if (a.width <= 0 || a.height <= 0 || b.width <= 0 || b.height <= 0) {
        return std::nullopt;
    }
    const std::int32_t left = std::max(a.left, b.left);
    const std::int32_t top = std::max(a.top, b.top);
    const std::int32_t right = std::min(a.right(), b.right());
    const std::int32_t bottom = std::min(a.bottom(), b.bottom());
    if (right > left && bottom > top) {
        return Rect{left, top, right - left, bottom - top};
    }
    return std::nullopt;
}

std::vector<Rect> suppress_overlap(std::vector<Rect> hits, const LocateCheck& check) {
    if (!hits.empty() && hits.front().width == 1 && hits.front().height == 1) {
        if (check) {
            check();
        }
        return hits;
    }
    std::vector<Rect> kept;
    std::map<std::pair<std::int32_t, std::int32_t>, std::vector<std::size_t>> grid;
    for (std::size_t index = 0; index < hits.size(); ++index) {
        if (index % 1024 == 0 && check) {
            check();
        }
        const Rect& h = hits[index];
        const std::pair<std::int32_t, std::int32_t> cell{floor_div(h.left, h.width),
                                                         floor_div(h.top, h.height)};
        bool overlaps = false;
        for (std::int32_t dy = -1; dy <= 1 && !overlaps; ++dy) {
            for (std::int32_t dx = -1; dx <= 1 && !overlaps; ++dx) {
                const auto it = grid.find({cell.first + dx, cell.second + dy});
                if (it == grid.end()) {
                    continue;
                }
                overlaps = std::ranges::any_of(
                    it->second, [&](std::size_t i) { return iou(kept[i], h) > kOverlapThreshold; });
            }
        }
        if (overlaps) {
            continue;
        }
        grid[cell].push_back(kept.size());
        kept.push_back(h);
    }
    return kept;
}

namespace {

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

} // namespace

std::vector<Rect> locate_exact(const Screenshot& haystack, const Screenshot& needle, bool grayscale,
                               const LocateCheck& check) {
    return scan_exact(haystack, needle, grayscale, check, false);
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

namespace {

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

} // namespace

std::vector<Rect> locate_matches(const Screenshot& haystack, const Screenshot& needle,
                                 std::optional<float> confidence, const LocateCheck& check) {
    return find_matches(haystack, needle, confidence, check, false);
}

void ensure_active(const autogui::Window& window) {
    if (!window.is_active() || window.is_minimized()) {
        throw Error(ErrorCode::PermissionDenied, "target window lost foreground focus");
    }
}

TargetHit locate_target(const TargetProbe& probe, const Screenshot& needle,
                        std::optional<float> confidence, std::chrono::duration<double> timeout,
                        const LocateCheck& check) {
    const auto start = probe.now();
    for (;;) {
        if (check) {
            check();
        }
        probe.require_active();
        const Rect window_rect = probe.window_rect();
        const Rect region = probe.region();
        const Screenshot frame = probe.capture(region);
        const std::vector<Rect> matches = find_matches(frame, needle, confidence, check, true);
        if (probe.is_active() && window_rect == probe.window_rect()) {
            if (matches.size() > 1) {
                throw Error(ErrorCode::InvalidArgument,
                            "multiple image matches; use a more distinctive template");
            }
            if (!matches.empty()) {
                const Rect& m = matches.front();
                return TargetHit{Rect{m.left + region.left, m.top + region.top, m.width, m.height},
                                 window_rect};
            }
        }
        const auto elapsed = probe.now() - start;
        if (elapsed >= timeout) {
            throw Error(ErrorCode::ImageNotFound, "image not found");
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(timeout - elapsed);
        probe.sleep(std::min<std::chrono::nanoseconds>(std::chrono::milliseconds(50), remaining));
    }
}

nlohmann::json locate_result(const Rect& found, bool clicked,
                             const std::optional<std::string>& display) {
    const autogui::Point point = autogui::center(found);
    nlohmann::json result;
    result["rect"] = {{"left", found.left},
                      {"top", found.top},
                      {"width", found.width},
                      {"height", found.height}};
    result["center"] = {{"x", point.x}, {"y", point.y}};
    result["clicked"] = clicked;
    result["display"] = display ? nlohmann::json(*display) : nlohmann::json(nullptr);
    result["coordinates"] = "windows desktop physical pixels";
    return result;
}

// ---------------------------------------------------------------------------
// Tool entry point (mcp/locate.rs `call`).

namespace {

// The only code that touches Display; mirrors rsautogui Display::{bounds,
// validate, contains, capture}.
[[nodiscard]] Rect display_region(const Display& display, const Rect& wanted) {
    display.validate();
    const auto fit = intersect(wanted, display.bounds());
    if (wanted.width <= 0 || wanted.height <= 0 || !fit || !(*fit == wanted)) {
        throw Error(ErrorCode::InvalidArgument,
                    "capture region must fit inside the selected display");
    }
    return wanted;
}

[[nodiscard]] Screenshot capture_region(autogui::AutoGui& gui, const Display* display,
                                        const Rect& region) {
    if (display == nullptr) {
        return gui.screenshot(region);
    }
    gui.check_safety();
    const Screenshot frame = display->capture(display_region(*display, region));
    gui.check_safety();
    return frame;
}

[[nodiscard]] Rect screen_region(autogui::AutoGui& gui, const autogui::Window& window,
                                 const Display* display) {
    Rect bounds;
    if (display != nullptr) {
        display->validate();
        bounds = display->bounds();
    } else {
        const autogui::Size size = gui.size();
        bounds = Rect{0, 0, size.width, size.height};
    }
    const auto region = intersect(window.box_rect(), bounds);
    if (!region) {
        throw Error(ErrorCode::InvalidArgument,
                    "target window is outside the selected display (default: primary)");
    }
    return *region;
}

// AutoGui::move_to_display: shared-cursor move with before/after validation.
void move_to_display(autogui::AutoGui& gui, const Display& display, autogui::Point point) {
    gui.check_safety();
    display.validate();
    const Rect bounds = display.bounds();
    if (point.x < bounds.left || point.y < bounds.top || point.x >= bounds.right() ||
        point.y >= bounds.bottom()) {
        throw Error(ErrorCode::InvalidArgument, "point is outside the selected display");
    }
    gui.move_to(point.x, point.y);
    const auto start = std::chrono::steady_clock::now();
    while (gui.position() != point) {
        gui.check_safety();
        if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(100)) {
            throw Error(ErrorCode::Input,
                        "cursor did not reach selected display point; no click sent");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    display.validate();
    gui.check_safety();
    if (gui.position() != point) {
        throw Error(ErrorCode::Input, "cursor moved during the configured pause; no click sent");
    }
}

} // namespace

ToolResult call_locate(Session& session, const std::string& name, const json& arguments,
                       const Check& check) {
    const auto cancel = [&check] {
        if (check) {
            check();
        }
    };
    const SearchArgs a = parse_search_args(arguments);
    std::optional<Display> display;
    if (a.display) {
        display = session.display(*a.display);
    }
    const SearchPlan plan = plan_search(a);
    const std::filesystem::path path = template_file(a.template_path);
    check_template_file_size(path);
    const Screenshot needle = scaled_template(path, plan.scale);
    check_template_pixels(needle);
    const autogui::Window window = session.target(a.target);
    session.activate(window, cancel);
    autogui::AutoGui& gui = session.gui();
    const Display* display_ptr = display ? &*display : nullptr;

    TargetProbe probe;
    probe.require_active = [&window] { ensure_active(window); };
    probe.is_active = [&window] { return window.is_active(); };
    probe.window_rect = [&window] { return window.box_rect(); };
    probe.region = [&] { return screen_region(gui, window, display_ptr); };
    probe.capture = [&](Rect region) { return capture_region(gui, display_ptr, region); };
    probe.now = [] { return std::chrono::steady_clock::now(); };
    probe.sleep = [](std::chrono::nanoseconds d) { std::this_thread::sleep_for(d); };
    const TargetHit hit = locate_target(probe, needle, plan.confidence,
                                        std::chrono::duration<double>(plan.timeout_seconds), cancel);
    const Rect found = hit.found;
    const autogui::Point point = autogui::center(found);
    const bool click = name == "click_image";
    if (click) {
        // Re-recognise the exact rectangle right before the click.
        const Screenshot frame = capture_region(gui, display_ptr, found);
        if (locate_matches(frame, needle, plan.confidence, cancel).empty()) {
            throw Error(ErrorCode::ImageNotFound, "image not found");
        }
        cancel();
        ensure_active(window);
        if (!(window.box_rect() == hit.window_bounds)) {
            throw Error(ErrorCode::InvalidArgument, "window moved; retry recognition");
        }
        if (display_ptr != nullptr) {
            move_to_display(gui, *display_ptr, point);
            cancel();
            ensure_active(window);
            display_ptr->validate();
            if (!(window.box_rect() == hit.window_bounds) || gui.position() != point) {
                throw Error(ErrorCode::InvalidArgument,
                            "target or cursor moved before click; retry recognition");
            }
            gui.click();
        } else {
            gui.move_to(point.x, point.y);
            cancel();
            ensure_active(window);
            gui.click();
        }
    }
    return ToolResult{locate_result(found, click, a.display), std::nullopt};
}

} // namespace cppautogui::native::parity
