#include "autogui/locate.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <thread>
#include <utility>

#include "autogui/error.hpp"
#include "autogui/fft_locate.hpp"

namespace autogui {

namespace {

[[nodiscard]] inline std::uint8_t luma(const std::uint8_t* rgb) noexcept {
    return static_cast<std::uint8_t>((299U * rgb[0] + 587U * rgb[1] + 114U * rgb[2] + 500U) /
                                     1000U);
}

[[nodiscard]] bool overlaps(Rect a, Rect b) noexcept {
    return a.left < b.right() && b.left < a.right() && a.top < b.bottom() && b.top < a.bottom();
}

[[nodiscard]] std::vector<Rect> suppress_overlap(std::vector<Rect> hits,
                                                 const CheckCallback& check) {
    std::vector<Rect> kept;
    kept.reserve(hits.size());
    for (const Rect& cand : hits) {
        if (check) {
            check();
        }
        const bool dup = std::any_of(kept.begin(), kept.end(),
                                     [cand](const Rect& prev) { return overlaps(prev, cand); });
        if (!dup) {
            kept.push_back(cand);
        }
    }
    return kept;
}

[[nodiscard]] double ncc_score(const Screenshot& hay, const Screenshot& needle, std::uint32_t ox,
                               std::uint32_t oy, bool gray) noexcept {
    const std::uint32_t nw = needle.width();
    const std::uint32_t nh = needle.height();
    const std::uint32_t hw = hay.width();
    const auto& hp = hay.pixels();
    const auto& np = needle.pixels();

    const std::size_t n =
        static_cast<std::size_t>(nw) * static_cast<std::size_t>(nh) * (gray ? 1U : 3U);
    double sum_h = 0.0;
    double sum_n = 0.0;
    for (std::uint32_t y = 0; y < nh; ++y) {
        for (std::uint32_t x = 0; x < nw; ++x) {
            const std::size_t hi = (static_cast<std::size_t>(oy + y) * hw + (ox + x)) * 3U;
            const std::size_t ni = (static_cast<std::size_t>(y) * nw + x) * 3U;
            if (gray) {
                sum_h += static_cast<double>(luma(&hp[hi]));
                sum_n += static_cast<double>(luma(&np[ni]));
            } else {
                sum_h += static_cast<double>(hp[hi]) + hp[hi + 1] + hp[hi + 2];
                sum_n += static_cast<double>(np[ni]) + np[ni + 1] + np[ni + 2];
            }
        }
    }
    const double mean_h = sum_h / static_cast<double>(n);
    const double mean_n = sum_n / static_cast<double>(n);

    double dot = 0.0;
    double var_h = 0.0;
    double var_n = 0.0;
    double ssd = 0.0;
    for (std::uint32_t y = 0; y < nh; ++y) {
        for (std::uint32_t x = 0; x < nw; ++x) {
            const std::size_t hi = (static_cast<std::size_t>(oy + y) * hw + (ox + x)) * 3U;
            const std::size_t ni = (static_cast<std::size_t>(y) * nw + x) * 3U;
            if (gray) {
                const double hv = static_cast<double>(luma(&hp[hi]));
                const double nv = static_cast<double>(luma(&np[ni]));
                const double dh = hv - mean_h;
                const double dn = nv - mean_n;
                dot += dh * dn;
                var_h += dh * dh;
                var_n += dn * dn;
                const double diff = hv - nv;
                ssd += diff * diff;
            } else {
                for (std::size_t c = 0; c < 3U; ++c) {
                    const double hv = static_cast<double>(hp[hi + c]);
                    const double nv = static_cast<double>(np[ni + c]);
                    const double dh = hv - mean_h;
                    const double dn = nv - mean_n;
                    dot += dh * dn;
                    var_h += dh * dh;
                    var_n += dn * dn;
                    const double diff = hv - nv;
                    ssd += diff * diff;
                }
            }
        }
    }

    if (var_n <= 1e-9) {
        // Flat template: use normalized RMSE similarity so different solid colors reject.
        const double rmse = std::sqrt(ssd / static_cast<double>(n));
        return std::clamp(1.0 - rmse / 255.0, -1.0, 1.0);
    }
    if (var_h <= 1e-9) {
        return 0.0;
    }
    return dot / std::sqrt(var_h * var_n);
}

[[nodiscard]] bool exact_match_at(const Screenshot& hay, const Screenshot& needle, std::uint32_t ox,
                                  std::uint32_t oy, bool gray) noexcept {
    const std::uint32_t nw = needle.width();
    const std::uint32_t nh = needle.height();
    const std::uint32_t hw = hay.width();
    const auto& hp = hay.pixels();
    const auto& np = needle.pixels();
    for (std::uint32_t y = 0; y < nh; ++y) {
        const std::size_t h_row = (static_cast<std::size_t>(oy + y) * hw + ox) * 3U;
        const std::size_t n_row = static_cast<std::size_t>(y) * nw * 3U;
        if (!gray) {
            if (!std::equal(np.begin() + static_cast<std::ptrdiff_t>(n_row),
                            np.begin() + static_cast<std::ptrdiff_t>(n_row + nw * 3U),
                            hp.begin() + static_cast<std::ptrdiff_t>(h_row))) {
                return false;
            }
        } else {
            for (std::uint32_t x = 0; x < nw; ++x) {
                if (luma(&hp[h_row + x * 3U]) != luma(&np[n_row + x * 3U])) {
                    return false;
                }
            }
        }
    }
    return true;
}

} // namespace

std::vector<Rect> locate_all_in(const Screenshot& haystack, const Screenshot& needle,
                                const LocateOptions& options, const CheckCallback& check) {
    if (haystack.width() == 0 || haystack.height() == 0 || needle.width() == 0 ||
        needle.height() == 0) {
        throw Error(ErrorCode::InvalidArgument, "screenshots must be non-empty");
    }
    if (options.step == 0) {
        throw Error(ErrorCode::InvalidArgument, "locate step must be positive");
    }
    if (options.confidence && (*options.confidence <= 0.0 || *options.confidence > 1.0)) {
        throw Error(ErrorCode::InvalidArgument, "confidence must be in (0.0, 1.0]");
    }

    const Screenshot cropped = options.region ? haystack.region(*options.region) : haystack;
    const std::int32_t base_x =
        options.region ? std::max<std::int32_t>(0, options.region->left) : 0;
    const std::int32_t base_y = options.region ? std::max<std::int32_t>(0, options.region->top) : 0;

    if (needle.width() > cropped.width() || needle.height() > cropped.height()) {
        return {};
    }

    const std::uint32_t cols = cropped.width() - needle.width() + 1U;
    const std::uint32_t rows = cropped.height() - needle.height() + 1U;
    const std::uint32_t step = options.step;

    if (options.confidence && step == 1U) {
        const std::uint64_t workload = static_cast<std::uint64_t>(cols) *
                                       static_cast<std::uint64_t>(rows) *
                                       static_cast<std::uint64_t>(needle.width()) *
                                       static_cast<std::uint64_t>(needle.height());
        if (workload > 2'000'000ULL) {
            auto hits = locate_confidence_fft(cropped, needle, options.grayscale,
                                              *options.confidence, check);
            for (auto& r : hits) {
                r.left += base_x;
                r.top += base_y;
            }
            return hits;
        }
    }

    const std::size_t num_rows = (rows + step - 1U) / step;
    const unsigned hw_threads = std::max(1U, std::min(8U, std::thread::hardware_concurrency()));
    const std::size_t threads = (static_cast<std::size_t>(cols) * rows >= 16384U && num_rows >= 4U)
                                    ? std::min<std::size_t>(hw_threads, num_rows)
                                    : 1U;

    using ScoredRect = std::pair<Rect, double>;
    std::vector<std::vector<ScoredRect>> bands(threads);
    std::atomic<bool> abort{false};

    const auto run_band = [&](std::size_t band_idx, std::uint32_t y_start, std::uint32_t y_end,
                              bool is_caller) {
        auto& out = bands[band_idx];
        for (std::uint32_t y = y_start; y < y_end; y += step) {
            if (abort.load(std::memory_order_relaxed)) {
                return;
            }
            if (is_caller && check) {
                try {
                    check();
                } catch (...) {
                    abort.store(true, std::memory_order_relaxed);
                    throw;
                }
            }
            for (std::uint32_t x = 0; x < cols; x += step) {
                if (options.confidence) {
                    const double score = ncc_score(cropped, needle, x, y, options.grayscale);
                    if (score + 1e-12 >= *options.confidence) {
                        out.emplace_back(Rect{base_x + static_cast<std::int32_t>(x),
                                              base_y + static_cast<std::int32_t>(y),
                                              static_cast<std::int32_t>(needle.width()),
                                              static_cast<std::int32_t>(needle.height())},
                                         score);
                    }
                } else if (exact_match_at(cropped, needle, x, y, options.grayscale)) {
                    out.emplace_back(Rect{base_x + static_cast<std::int32_t>(x),
                                          base_y + static_cast<std::int32_t>(y),
                                          static_cast<std::int32_t>(needle.width()),
                                          static_cast<std::int32_t>(needle.height())},
                                     1.0);
                }
            }
        }
    };

    const std::uint32_t band_rows = static_cast<std::uint32_t>((rows + threads - 1U) / threads);
    std::exception_ptr caller_error;
    {
        std::vector<std::jthread> workers;
        workers.reserve(threads > 0 ? threads - 1U : 0U);
        for (std::size_t b = 1; b < threads; ++b) {
            const std::uint32_t ys = static_cast<std::uint32_t>(b) * band_rows;
            const std::uint32_t ye = std::min(rows, ys + band_rows);
            workers.emplace_back([&, b, ys, ye]() { run_band(b, ys, ye, false); });
        }
        try {
            run_band(0, 0, std::min(rows, band_rows), true);
        } catch (...) {
            caller_error = std::current_exception();
        }
    }
    if (caller_error) {
        std::rethrow_exception(caller_error);
    }

    std::vector<ScoredRect> combined;
    for (auto& band : bands) {
        combined.insert(combined.end(), band.begin(), band.end());
    }
    if (options.confidence) {
        std::sort(combined.begin(), combined.end(), [](const ScoredRect& a, const ScoredRect& b) {
            if (a.second != b.second) {
                return a.second > b.second;
            }
            if (a.first.top != b.first.top) {
                return a.first.top < b.first.top;
            }
            return a.first.left < b.first.left;
        });
    }

    std::vector<Rect> rects;
    rects.reserve(combined.size());
    for (const auto& [r, _] : combined) {
        rects.push_back(r);
    }
    return suppress_overlap(std::move(rects), check);
}

std::optional<Rect> locate_in(const Screenshot& haystack, const Screenshot& needle,
                              const LocateOptions& options, const CheckCallback& check) {
    const auto hits = locate_all_in(haystack, needle, options, check);
    if (hits.empty()) {
        return std::nullopt;
    }
    return hits.front();
}

std::optional<Point> first_center(const std::vector<Rect>& hits) noexcept {
    if (hits.empty()) {
        return std::nullopt;
    }
    return center(hits.front());
}

} // namespace autogui
