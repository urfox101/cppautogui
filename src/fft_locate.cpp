#include "autogui/fft_locate.hpp"

#include "autogui/error.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <type_traits>
#include <utility>
#include <vector>

namespace autogui {
namespace {

constexpr double kFlatVarianceThreshold = 1e-9;
constexpr double kWindowVarianceEpsilon = 1e-12;
constexpr double kApproxThresholdMargin = 1e-6;
constexpr double kMaxChannelValue = 255.0;
constexpr double kLumaR = 0.299;
constexpr double kLumaG = 0.587;
constexpr double kLumaB = 0.114;
constexpr std::size_t kCheckRowInterval = 16U;
constexpr std::size_t kCheckCandidateInterval = 1024U;

struct Candidate {
    std::int32_t left{0};
    std::int32_t top{0};
    double score{0.0};
};

template <typename T>
[[nodiscard]] constexpr std::size_t to_dim(T value) noexcept {
    if constexpr (std::is_signed_v<T>) {
        return value > 0 ? static_cast<std::size_t>(value) : std::size_t{0};
    } else {
        return static_cast<std::size_t>(value);
    }
}

void invoke_check(const CheckCallback& check) {
    if (check) {
        check();
    }
}

[[nodiscard]] bool mul_overflows(std::size_t a, std::size_t b) noexcept {
    return a != 0U && b > (std::numeric_limits<std::size_t>::max() / a);
}

[[nodiscard]] std::vector<std::vector<double>> extract_planes(
    const Screenshot& img,
    std::size_t width,
    std::size_t height,
    bool grayscale) {
    const auto& px = img.pixels();
    const std::size_t pixel_count = width * height;
    if (px.size() != pixel_count * 3U) {
        throw Error(ErrorCode::InvalidArgument, "Screenshot pixel buffer size does not match dimensions");
    }

    if (grayscale) {
        std::vector<double> gray(pixel_count);
        for (std::size_t i = 0; i < pixel_count; ++i) {
            const std::size_t base = i * 3U;
            gray[i] = kLumaR * static_cast<double>(px[base]) +
                      kLumaG * static_cast<double>(px[base + 1U]) +
                      kLumaB * static_cast<double>(px[base + 2U]);
        }
        std::vector<std::vector<double>> planes;
        planes.push_back(std::move(gray));
        return planes;
    }

    std::vector<std::vector<double>> planes(3U, std::vector<double>(pixel_count));
    for (std::size_t i = 0; i < pixel_count; ++i) {
        const std::size_t base = i * 3U;
        planes[0][i] = static_cast<double>(px[base]);
        planes[1][i] = static_cast<double>(px[base + 1U]);
        planes[2][i] = static_cast<double>(px[base + 2U]);
    }
    return planes;
}

[[nodiscard]] double direct_ncc(
    const std::vector<std::vector<double>>& haystack_planes,
    std::size_t haystack_w,
    const std::vector<std::vector<double>>& needle_zero_mean,
    double template_var_sum,
    std::size_t x,
    std::size_t y,
    std::size_t needle_w,
    std::size_t needle_h) noexcept {
    const std::size_t channels = haystack_planes.size();
    const double area = static_cast<double>(needle_w * needle_h);

    double numerator = 0.0;
    double haystack_var_sum = 0.0;

    for (std::size_t c = 0; c < channels; ++c) {
        const auto& h_plane = haystack_planes[c];
        const auto& t_zero = needle_zero_mean[c];

        double sum_h = 0.0;
        for (std::size_t v = 0; v < needle_h; ++v) {
            const std::size_t h_row = (y + v) * haystack_w + x;
            for (std::size_t u = 0; u < needle_w; ++u) {
                sum_h += h_plane[h_row + u];
            }
        }
        const double mean_h = sum_h / area;

        double ch_num = 0.0;
        double ch_var = 0.0;
        for (std::size_t v = 0; v < needle_h; ++v) {
            const std::size_t h_row = (y + v) * haystack_w + x;
            const std::size_t t_row = v * needle_w;
            for (std::size_t u = 0; u < needle_w; ++u) {
                const double dh = h_plane[h_row + u] - mean_h;
                ch_num += dh * t_zero[t_row + u];
                ch_var += dh * dh;
            }
        }
        numerator += ch_num;
        haystack_var_sum += ch_var;
    }

    if (haystack_var_sum <= kWindowVarianceEpsilon || template_var_sum <= kWindowVarianceEpsilon) {
        return 0.0;
    }

    const double denom = std::sqrt(haystack_var_sum * template_var_sum);
    if (denom <= kWindowVarianceEpsilon) {
        return 0.0;
    }
    return std::clamp(numerator / denom, -1.0, 1.0);
}

[[nodiscard]] double direct_rmse_score(
    const std::vector<std::vector<double>>& haystack_planes,
    std::size_t haystack_w,
    const std::vector<double>& template_means,
    std::size_t x,
    std::size_t y,
    std::size_t needle_w,
    std::size_t needle_h) noexcept {
    const std::size_t channels = haystack_planes.size();
    const double total_samples = static_cast<double>(channels * needle_w * needle_h);

    double sq_err = 0.0;
    for (std::size_t c = 0; c < channels; ++c) {
        const auto& h_plane = haystack_planes[c];
        const double target = template_means[c];
        for (std::size_t v = 0; v < needle_h; ++v) {
            const std::size_t h_row = (y + v) * haystack_w + x;
            for (std::size_t u = 0; u < needle_w; ++u) {
                const double diff = h_plane[h_row + u] - target;
                sq_err += diff * diff;
            }
        }
    }

    const double rmse = std::sqrt(std::max(0.0, sq_err / total_samples));
    return std::clamp(1.0 - (rmse / kMaxChannelValue), 0.0, 1.0);
}

[[nodiscard]] bool rects_overlap(const Rect& a, const Rect& b) noexcept {
    if (a.width <= 0 || a.height <= 0 || b.width <= 0 || b.height <= 0) {
        return false;
    }
    const auto a_left = static_cast<std::int64_t>(a.left);
    const auto a_top = static_cast<std::int64_t>(a.top);
    const auto a_right = a_left + static_cast<std::int64_t>(a.width);
    const auto a_bottom = a_top + static_cast<std::int64_t>(a.height);
    const auto b_left = static_cast<std::int64_t>(b.left);
    const auto b_top = static_cast<std::int64_t>(b.top);
    const auto b_right = b_left + static_cast<std::int64_t>(b.width);
    const auto b_bottom = b_top + static_cast<std::int64_t>(b.height);
    return a_left < b_right && a_right > b_left && a_top < b_bottom && a_bottom > b_top;
}

}  // namespace

std::size_t next_pow2(std::size_t n) noexcept {
    if (n <= 1U) {
        return 1U;
    }
    constexpr std::size_t kMaxPow2 =
        std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
    if (n > kMaxPow2) {
        return 0U;
    }
    return std::bit_ceil(n);
}

void fft_1d(std::span<std::complex<double>> data, bool inverse) {
    const std::size_t n = data.size();
    if (n <= 1U) {
        return;
    }
    if (!std::has_single_bit(n)) {
        throw Error(ErrorCode::InvalidArgument, "fft_1d length must be a power of two");
    }

    for (std::size_t i = 1U, j = 0U; i < n; ++i) {
        std::size_t bit = n >> 1U;
        for (; (j & bit) != 0U; bit >>= 1U) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(data[i], data[j]);
        }
    }

    for (std::size_t len = 2U; len <= n; len <<= 1U) {
        const std::size_t half = len >> 1U;
        const double angle =
            (inverse ? 2.0 : -2.0) * std::numbers::pi / static_cast<double>(len);
        const std::complex<double> wlen{std::cos(angle), std::sin(angle)};

        for (std::size_t i = 0U; i < n; i += len) {
            std::complex<double> w{1.0, 0.0};
            for (std::size_t j = 0U; j < half; ++j) {
                const std::complex<double> u = data[i + j];
                const std::complex<double> v = data[i + j + half] * w;
                data[i + j] = u + v;
                data[i + j + half] = u - v;
                w *= wlen;
            }
        }
    }

    if (inverse) {
        const double inv_n = 1.0 / static_cast<double>(n);
        for (auto& sample : data) {
            sample *= inv_n;
        }
    }
}

void fft_2d(
    std::span<std::complex<double>> data,
    std::size_t width,
    std::size_t height,
    bool inverse) {
    if (width == 0U || height == 0U || !std::has_single_bit(width) ||
        !std::has_single_bit(height)) {
        throw Error(ErrorCode::InvalidArgument, "fft_2d width and height must be positive powers of two");
    }
    if (mul_overflows(width, height) || data.size() != width * height) {
        throw Error(ErrorCode::InvalidArgument, "fft_2d buffer size does not match width * height");
    }

    for (std::size_t y = 0U; y < height; ++y) {
        fft_1d(data.subspan(y * width, width), inverse);
    }

    std::vector<std::complex<double>> column(height);
    for (std::size_t x = 0U; x < width; ++x) {
        for (std::size_t y = 0U; y < height; ++y) {
            column[y] = data[y * width + x];
        }
        fft_1d(column, inverse);
        for (std::size_t y = 0U; y < height; ++y) {
            data[y * width + x] = column[y];
        }
    }
}

IntegralImage::IntegralImage(
    std::span<const double> plane,
    std::size_t width,
    std::size_t height)
    : width_(width), height_(height) {
    if (mul_overflows(width, height) || plane.size() != width * height) {
        throw Error(ErrorCode::InvalidArgument, "IntegralImage plane size does not match width * height");
    }
    if (width == std::numeric_limits<std::size_t>::max() ||
        height == std::numeric_limits<std::size_t>::max() ||
        mul_overflows(width + 1U, height + 1U)) {
        throw Error(ErrorCode::InvalidArgument, "IntegralImage dimensions overflow");
    }

    const std::size_t stride = width_ + 1U;
    const std::size_t table_size = stride * (height_ + 1U);
    sum_.assign(table_size, 0.0);
    sq_sum_.assign(table_size, 0.0);

    for (std::size_t y = 0U; y < height_; ++y) {
        double row_sum = 0.0;
        double row_sq_sum = 0.0;
        const std::size_t src_row = y * width_;
        const std::size_t dst_row = (y + 1U) * stride;
        const std::size_t prev_row = y * stride;

        for (std::size_t x = 0U; x < width_; ++x) {
            const double val = plane[src_row + x];
            row_sum += val;
            row_sq_sum += val * val;
            sum_[dst_row + x + 1U] = sum_[prev_row + x + 1U] + row_sum;
            sq_sum_[dst_row + x + 1U] = sq_sum_[prev_row + x + 1U] + row_sq_sum;
        }
    }
}

void IntegralImage::validate_window(
    std::size_t x,
    std::size_t y,
    std::size_t w,
    std::size_t h) const {
    if (w > width_ || h > height_ || x > width_ - w || y > height_ - h) {
        throw Error(ErrorCode::InvalidArgument, "IntegralImage query window out of bounds");
    }
}

double IntegralImage::query_table(
    const std::vector<double>& table,
    std::size_t x,
    std::size_t y,
    std::size_t w,
    std::size_t h) const noexcept {
    if (w == 0U || h == 0U) {
        return 0.0;
    }
    const std::size_t stride = width_ + 1U;
    const std::size_t x1 = x;
    const std::size_t y1 = y;
    const std::size_t x2 = x + w;
    const std::size_t y2 = y + h;

    return table[y2 * stride + x2] - table[y1 * stride + x2] -
           table[y2 * stride + x1] + table[y1 * stride + x1];
}

double IntegralImage::sum(
    std::size_t x,
    std::size_t y,
    std::size_t w,
    std::size_t h) const {
    validate_window(x, y, w, h);
    return query_table(sum_, x, y, w, h);
}

double IntegralImage::sq_sum(
    std::size_t x,
    std::size_t y,
    std::size_t w,
    std::size_t h) const {
    validate_window(x, y, w, h);
    return query_table(sq_sum_, x, y, w, h);
}

double IntegralImage::window_variance_sum(
    std::size_t x,
    std::size_t y,
    std::size_t w,
    std::size_t h) const {
    validate_window(x, y, w, h);
    if (w == 0U || h == 0U) {
        return 0.0;
    }
    const double s = query_table(sum_, x, y, w, h);
    const double sq = query_table(sq_sum_, x, y, w, h);
    const double area = static_cast<double>(w * h);
    return std::max(0.0, sq - (s * s) / area);
}

std::vector<Rect> locate_confidence_fft(
    const Screenshot& haystack,
    const Screenshot& needle,
    bool grayscale,
    double threshold,
    const CheckCallback& check) {
    invoke_check(check);

    if (!std::isfinite(threshold) || threshold < 0.0 || threshold > 1.0) {
        throw Error(ErrorCode::InvalidArgument, "Confidence threshold must be finite and in [0.0, 1.0]");
    }

    const std::size_t haystack_w = to_dim(haystack.width());
    const std::size_t haystack_h = to_dim(haystack.height());
    const std::size_t needle_w = to_dim(needle.width());
    const std::size_t needle_h = to_dim(needle.height());

    if (needle_w == 0U || needle_h == 0U) {
        throw Error(ErrorCode::InvalidArgument, "Needle screenshot must have positive dimensions");
    }
    if (haystack_w == 0U || haystack_h == 0U || needle_w > haystack_w || needle_h > haystack_h) {
        return {};
    }

    const auto haystack_planes = extract_planes(haystack, haystack_w, haystack_h, grayscale);
    const auto needle_planes = extract_planes(needle, needle_w, needle_h, grayscale);
    invoke_check(check);

    const std::size_t channels = haystack_planes.size();
    const std::size_t needle_area = needle_w * needle_h;
    const double area_d = static_cast<double>(needle_area);
    const double total_samples = static_cast<double>(channels * needle_area);

    std::vector<double> template_means(channels, 0.0);
    std::vector<std::vector<double>> needle_zero_mean(channels, std::vector<double>(needle_area));
    double template_var_sum = 0.0;

    for (std::size_t c = 0U; c < channels; ++c) {
        const auto& n_plane = needle_planes[c];
        double sum_t = 0.0;
        for (double val : n_plane) {
            sum_t += val;
        }
        const double mean_t = sum_t / area_d;
        template_means[c] = mean_t;

        double ch_var = 0.0;
        for (std::size_t i = 0U; i < needle_area; ++i) {
            const double diff = n_plane[i] - mean_t;
            needle_zero_mean[c][i] = diff;
            ch_var += diff * diff;
        }
        template_var_sum += ch_var;
    }

    const double template_variance = template_var_sum / total_samples;

    std::vector<IntegralImage> integrals;
    integrals.reserve(channels);
    for (std::size_t c = 0U; c < channels; ++c) {
        integrals.emplace_back(haystack_planes[c], haystack_w, haystack_h);
        invoke_check(check);
    }

    const std::size_t out_w = haystack_w - needle_w + 1U;
    const std::size_t out_h = haystack_h - needle_h + 1U;
    std::vector<Candidate> candidates;

    if (template_variance <= kFlatVarianceThreshold) {
        for (std::size_t y = 0U; y < out_h; ++y) {
            if ((y % kCheckRowInterval) == 0U) {
                invoke_check(check);
            }
            for (std::size_t x = 0U; x < out_w; ++x) {
                double approx_sq_err = 0.0;
                for (std::size_t c = 0U; c < channels; ++c) {
                    const double s = integrals[c].sum(x, y, needle_w, needle_h);
                    const double sq = integrals[c].sq_sum(x, y, needle_w, needle_h);
                    const double t = template_means[c];
                    const double ch_err = sq - 2.0 * t * s + area_d * t * t;
                    approx_sq_err += std::max(0.0, ch_err);
                }
                const double approx_rmse = std::sqrt(approx_sq_err / total_samples);
                const double approx_score =
                    std::clamp(1.0 - (approx_rmse / kMaxChannelValue), 0.0, 1.0);

                if (approx_score + kApproxThresholdMargin >= threshold) {
                    const double exact_score = direct_rmse_score(
                        haystack_planes,
                        haystack_w,
                        template_means,
                        x,
                        y,
                        needle_w,
                        needle_h);
                    if (exact_score >= threshold) {
                        candidates.push_back(Candidate{
                            static_cast<std::int32_t>(x),
                            static_cast<std::int32_t>(y),
                            exact_score});
                    }
                }
            }
        }
    } else {
        const std::size_t fft_w = next_pow2(haystack_w);
        const std::size_t fft_h = next_pow2(haystack_h);
        if (fft_w == 0U || fft_h == 0U || mul_overflows(fft_w, fft_h)) {
            throw Error(ErrorCode::InvalidArgument, "FFT dimensions overflow");
        }

        const std::size_t fft_size = fft_w * fft_h;
        std::vector<std::complex<double>> corr_freq(fft_size, std::complex<double>{0.0, 0.0});
        std::vector<std::complex<double>> h_buf(fft_size);
        std::vector<std::complex<double>> t_buf(fft_size);

        for (std::size_t c = 0U; c < channels; ++c) {
            invoke_check(check);

            std::fill(h_buf.begin(), h_buf.end(), std::complex<double>{0.0, 0.0});
            const auto& h_plane = haystack_planes[c];
            for (std::size_t y = 0U; y < haystack_h; ++y) {
                const std::size_t src_row = y * haystack_w;
                const std::size_t dst_row = y * fft_w;
                for (std::size_t x = 0U; x < haystack_w; ++x) {
                    h_buf[dst_row + x] = std::complex<double>{h_plane[src_row + x], 0.0};
                }
            }
            fft_2d(h_buf, fft_w, fft_h, false);
            invoke_check(check);

            std::fill(t_buf.begin(), t_buf.end(), std::complex<double>{0.0, 0.0});
            const auto& t_plane = needle_zero_mean[c];
            for (std::size_t y = 0U; y < needle_h; ++y) {
                const std::size_t src_row = y * needle_w;
                const std::size_t dst_row = y * fft_w;
                for (std::size_t x = 0U; x < needle_w; ++x) {
                    t_buf[dst_row + x] = std::complex<double>{t_plane[src_row + x], 0.0};
                }
            }
            fft_2d(t_buf, fft_w, fft_h, false);

            for (std::size_t i = 0U; i < fft_size; ++i) {
                corr_freq[i] += h_buf[i] * std::conj(t_buf[i]);
            }
        }

        invoke_check(check);
        fft_2d(corr_freq, fft_w, fft_h, true);
        invoke_check(check);

        for (std::size_t y = 0U; y < out_h; ++y) {
            if ((y % kCheckRowInterval) == 0U) {
                invoke_check(check);
            }
            const std::size_t corr_row = y * fft_w;
            for (std::size_t x = 0U; x < out_w; ++x) {
                double haystack_var_sum = 0.0;
                for (std::size_t c = 0U; c < channels; ++c) {
                    haystack_var_sum += integrals[c].window_variance_sum(x, y, needle_w, needle_h);
                }
                if (haystack_var_sum <= kWindowVarianceEpsilon) {
                    continue;
                }

                const double denom = std::sqrt(haystack_var_sum * template_var_sum);
                if (denom <= kWindowVarianceEpsilon) {
                    continue;
                }

                const double approx = corr_freq[corr_row + x].real() / denom;
                if (approx + kApproxThresholdMargin >= threshold) {
                    const double exact = direct_ncc(
                        haystack_planes,
                        haystack_w,
                        needle_zero_mean,
                        template_var_sum,
                        x,
                        y,
                        needle_w,
                        needle_h);
                    if (exact >= threshold) {
                        candidates.push_back(Candidate{
                            static_cast<std::int32_t>(x),
                            static_cast<std::int32_t>(y),
                            exact});
                    }
                }
            }
        }
    }

    std::sort(
        candidates.begin(),
        candidates.end(),
        [](const Candidate& a, const Candidate& b) {
            if (a.score != b.score) {
                return a.score > b.score;
            }
            if (a.top != b.top) {
                return a.top < b.top;
            }
            return a.left < b.left;
        });

    std::vector<Rect> results;
    const auto nw_i32 = static_cast<std::int32_t>(needle_w);
    const auto nh_i32 = static_cast<std::int32_t>(needle_h);

    for (std::size_t i = 0U; i < candidates.size(); ++i) {
        if ((i % kCheckCandidateInterval) == 0U) {
            invoke_check(check);
        }
        const Rect rect{candidates[i].left, candidates[i].top, nw_i32, nh_i32};
        bool overlaps = false;
        for (const auto& accepted : results) {
            if (rects_overlap(rect, accepted)) {
                overlaps = true;
                break;
            }
        }
        if (!overlaps) {
            results.push_back(rect);
        }
    }

    return results;
}

}  // namespace autogui
