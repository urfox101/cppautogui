#include "locate_tools.hpp"

#include "args_decode.hpp"
#include "image_file.hpp"
#include "session.hpp"
#include "win32.hpp"

#include <autogui/fft_locate.hpp>
#include <autogui/locate.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cctype>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include <emmintrin.h>
#include <tmmintrin.h>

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

    // The direct score and the two terms it is made of.
    struct Score {
        double value;
        double covariance;
        double patch_variance;
    };

    [[nodiscard]] Score score(const Screenshot& hay, const Screenshot& needle, std::size_t x,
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
            return {1.0 - std::sqrt(squared_error / (static_cast<double>(count) *
                                                     static_cast<double>(channels))) /
                              255.0,
                    covariance, patch_variance};
        }
        if (patch_variance <= 1e-9) {
            return {0.0, covariance, patch_variance};
        }
        return {std::clamp(covariance / std::sqrt(variance * patch_variance), -1.0, 1.0), covariance,
                patch_variance};
    }

    [[nodiscard]] double score_at(const Screenshot& hay, const Screenshot& needle, std::size_t x,
                                  std::size_t y) const {
        return score(hay, needle, x, y).value;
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

// ---------------------------------------------------------------------------
// Tiled FFT correlation of confidence.rs (tiled_correlation): tile geometry,
// the conjugated template spectra and one tile's correlation.

class FftTiles {
  public:
    using Complex = std::complex<double>;

    FftTiles(const Screenshot& hay, const Screenshot& needle, const Template& tpl)
        : hay_(hay), tpl_(tpl), nw_(needle.width()), nh_(needle.height()) {
        side_ = autogui::next_pow2(std::max<std::size_t>(256, 2 * std::max(nw_, nh_)));
        const std::size_t hay_side = autogui::next_pow2(std::max<std::size_t>(hay.width(), hay.height()));
        side_ = std::min(side_, hay_side);
        step_x_ = side_ - nw_ + 1;
        step_y_ = side_ - nh_ + 1;
    }

    [[nodiscard]] std::size_t side() const noexcept { return side_; }
    [[nodiscard]] std::size_t step_x() const noexcept { return step_x_; }
    [[nodiscard]] std::size_t step_y() const noexcept { return step_y_; }

    // Conjugated spectra of the zero-padded, mean-subtracted template.
    void prepare_spectra(const LocateCheck& check) {
        spectra_.assign(tpl_.channels, std::vector<Complex>(side_ * side_));
        for (std::size_t channel = 0; channel < tpl_.channels; ++channel) {
            auto& spectrum = spectra_[channel];
            for (std::size_t y = 0; y < nh_; ++y) {
                for (std::size_t x = 0; x < nw_; ++x) {
                    spectrum[y * side_ + x] = Complex(tpl_.centered[channel][y * nw_ + x], 0.0);
                }
            }
            autogui::fft_2d(spectrum, side_, side_, false);
            for (Complex& value : spectrum) {
                value = std::conj(value);
            }
            if (check) {
                check();
            }
        }
    }

    // The correlation of the tile at (tx, ty); `tile` is scratch space.
    void correlate(std::size_t tx, std::size_t ty, std::vector<Complex>& accumulator,
                   std::vector<Complex>& tile) const {
        const std::size_t hw = hay_.width();
        const std::size_t hh = hay_.height();
        accumulator.resize(side_ * side_);
        tile.resize(side_ * side_);
        std::fill(accumulator.begin(), accumulator.end(), Complex{});
        for (std::size_t channel = 0; channel < tpl_.channels; ++channel) {
            for (std::size_t y = 0; y < side_; ++y) {
                for (std::size_t x = 0; x < side_; ++x) {
                    const std::size_t gx = tx + x;
                    const std::size_t gy = ty + y;
                    tile[y * side_ + x] =
                        gx < hw && gy < hh
                            ? Complex(channel_value(hay_, gy * hw + gx, channel, tpl_.gray), 0.0)
                            : Complex{};
                }
            }
            autogui::fft_2d(tile, side_, side_, false);
            const auto& spectrum = spectra_[channel];
            for (std::size_t i = 0; i < tile.size(); ++i) {
                accumulator[i] += tile[i] * spectrum[i];
            }
        }
        autogui::fft_2d(accumulator, side_, side_, true);
    }

  private:
    const Screenshot& hay_;
    const Template& tpl_;
    std::size_t nw_;
    std::size_t nh_;
    std::size_t side_{0};
    std::size_t step_x_{1};
    std::size_t step_y_{1};
    std::vector<std::vector<Complex>> spectra_;
};

// Normalized cross-correlation of large searches: tiled FFT correlation (the
// cross term) with exact integer patch statistics from prefix sums, every
// accepted window verified by the direct scorer. Mirrors confidence.rs
// (tiled_correlation + window_statistics + score_at). The calling thread
// polls `check` while worker threads process tiles.
[[nodiscard]] std::vector<Candidate> fft_candidates(const Screenshot& hay, const Screenshot& needle,
                                                    const Template& tpl, float threshold,
                                                    const LocateCheck& check) {
    using Complex = FftTiles::Complex;
    const std::size_t hw = hay.width();
    const std::size_t hh = hay.height();
    const std::size_t nw = needle.width();
    const std::size_t nh = needle.height();
    const std::size_t columns = hw - nw + 1;
    const std::size_t rows = hh - nh + 1;
    FftTiles fft(hay, needle, tpl);
    const std::size_t side = fft.side();
    const std::size_t step_x = fft.step_x();
    const std::size_t step_y = fft.step_y();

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
    fft.prepare_spectra(check);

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
        std::vector<Complex> accumulator;
        std::vector<Complex> tile;
        std::vector<Candidate> local;
        try {
            for (;;) {
                const std::size_t index = next_tile.fetch_add(1);
                if (index >= tiles.size() || abort.load()) {
                    break;
                }
                const auto [tx, ty] = tiles[index];
                fft.correlate(tx, ty, accumulator, tile);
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

// ---------------------------------------------------------------------------
// Exhaustive correlation search with exact early rejection.
//
// For a window with channel means mu_c and patch variance pv (the sum of the
// squared deviations from mu_c), the direct score is cov / sqrt(var * pv)
// with cov = sum_i (h_i - mu_c) a_i, a the centred template. Split the
// template samples into a prefix P and the rest R; Cauchy-Schwarz gives
//   cov <= sum_P (h - mu) a + sqrt(pv) * sqrt(sum_R a^2).
// Samples are ordered by decreasing a^2, so a short prefix removes most of
// the template energy and the bound falls below the threshold for almost
// every window. The bound is widened by rigorous slack for every rounding of
// both this computation and Template::score, and the windows it cannot reject
// are scored by Template::score itself. The accepted windows and their scores
// are therefore exactly those of scoring every window.

constexpr double kUnitRoundoff = 0x1p-53;
// Absolute threshold margin for the relative rounding of the bound (square
// roots, divisions and energy sums).
constexpr double kBoundMargin = 1e-12 + 1e-7;
// The SIMD prefix accumulates int16 products in int32: at most 256 samples of
// 255 * kQuantMax stay below 2^31.
constexpr std::size_t kMaxPrefix = 256;
constexpr std::int32_t kQuantMax = 32000;
// Windows per SIMD block; planes carry this much padding per row.
constexpr std::size_t kBlock = 16;
// Template size that keeps every window statistic exact: a window's sum of
// squares (at most 255^2 * pixels) fits uint32, so modular uint32 column and
// sliding sums are exact, and count * that sum stays below 2^53 in doubles.
constexpr std::size_t kMaxSearchPixels = 65'536;

// Helper threads for searches of about a millisecond, where creating threads
// per call would cost as much as the search. One search at a time leases
// them; the threads start on first use and are never joined: idle helpers
// wait on a condition variable and end with the process.
class HelperPool {
  public:
    static constexpr std::size_t kMaxHelpers = 7;

    static HelperPool& instance() {
        static auto* pool = new HelperPool(); // intentionally never destroyed
        return *pool;
    }

    [[nodiscard]] std::mutex& lease() noexcept { return lease_; }

    // With the lease held: starts helpers up to `wanted` and returns how many exist.
    [[nodiscard]] std::size_t reserve(std::size_t wanted) {
        wanted = std::min(wanted, kMaxHelpers);
        while (threads_ < wanted) {
            try {
                std::thread([this] { loop(); }).detach();
            } catch (const std::system_error&) {
                break; // run with the helpers that exist
            }
            ++threads_;
        }
        return std::min(wanted, threads_);
    }

    // With the lease held: runs `task` (which must not throw) on `count` helpers.
    void start(std::size_t count, const std::function<void()>* task) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            task_ = task;
            unclaimed_ = count;
            running_ = count;
            ++generation_;
        }
        wake_.notify_all();
    }

    // Waits up to `slice`; true once every started helper has finished.
    [[nodiscard]] bool finished_within(std::chrono::milliseconds slice) {
        std::unique_lock<std::mutex> lock(mutex_);
        return done_.wait_for(lock, slice, [this] { return running_ == 0; });
    }

  private:
    HelperPool() = default;

    void loop() {
        std::uint64_t seen = 0;
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            wake_.wait(lock, [&] { return generation_ != seen && unclaimed_ > 0; });
            seen = generation_;
            --unclaimed_;
            const std::function<void()>* task = task_;
            lock.unlock();
            (*task)();
            lock.lock();
            if (--running_ == 0) {
                done_.notify_all();
            }
        }
    }

    std::mutex lease_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable done_;
    std::size_t threads_{0};
    const std::function<void()>* task_{nullptr};
    std::size_t unclaimed_{0};
    std::size_t running_{0};
    std::uint64_t generation_{0};
};

class CorrelationSearch {
  public:
    struct Hit {
        std::size_t x;
        std::size_t y;
        Template::Score score;
    };

    [[nodiscard]] static bool supports(const Screenshot& needle) noexcept {
        return static_cast<std::uint64_t>(needle.width()) * needle.height() <= kMaxSearchPixels;
    }

    CorrelationSearch(const Screenshot& hay, const Screenshot& needle, const Template& tpl,
                      double wanted)
        : hay_(hay), needle_(needle), tpl_(tpl), wanted_(wanted), hw_(hay.width()),
          nw_(needle.width()), nh_(needle.height()), columns_(hw_ - nw_ + 1),
          rows_(hay.height() - nh_ + 1), channels_(tpl.channels), count_(nw_ * nh_),
          pitch_(hw_ + kBlock), row_stride_(channels_ * pitch_) {
        prepare_samples();
        prepare_prefix();
    }

    // Every window whose direct score + 1e-12 reaches the threshold, in no
    // order; nullopt once the rejected windows cost more than `budget`
    // template samples.
    [[nodiscard]] std::optional<std::vector<Hit>> run(std::uint64_t budget,
                                                      const LocateCheck& check) const;

  private:
    struct Scratch {
        std::vector<std::uint8_t> planes;
        std::vector<std::int32_t> column_sum;
        std::vector<std::int32_t> column_square;
        std::vector<std::int32_t> quad_sum; // sums of four adjacent columns
        std::vector<std::uint32_t> quad_square;
        std::vector<std::int32_t> window_sum;
        std::vector<std::uint32_t> window_square;
        std::vector<std::uint8_t> zeros;
        std::vector<std::int32_t> prefix;
        std::vector<std::uint32_t> survivors;
    };
    // Lends a Scratch from a process-wide cache and returns it on destruction,
    // so the buffers outlive the call, which saves their allocation and first
    // touch in the next search. Not thread_local: with MinGW's emutls the TLS
    // block of an exiting thread can be freed before thread_local destructors
    // run, which corrupted the heap whenever a searching thread exited.
    class ScratchLease {
      public:
        ScratchLease() {
            Cache& cache = instance();
            {
                const std::lock_guard<std::mutex> lock(cache.mutex);
                if (!cache.idle.empty()) {
                    scratch_ = std::move(cache.idle.back());
                    cache.idle.pop_back();
                }
            }
            if (!scratch_) {
                scratch_ = std::make_unique<Scratch>();
            }
        }
        ~ScratchLease() {
            Cache& cache = instance();
            try {
                const std::lock_guard<std::mutex> lock(cache.mutex);
                cache.idle.push_back(std::move(scratch_));
            } catch (...) {
                // Out of memory: the scratch is freed instead of cached.
            }
        }
        ScratchLease(const ScratchLease&) = delete;
        ScratchLease& operator=(const ScratchLease&) = delete;
        [[nodiscard]] Scratch& get() noexcept { return *scratch_; }

      private:
        struct Cache {
            std::mutex mutex;
            std::vector<std::unique_ptr<Scratch>> idle;
        };
        static Cache& instance() {
            static auto* cache = new Cache(); // intentionally never destroyed
            return *cache;
        }
        std::unique_ptr<Scratch> scratch_;
    };
    struct Shared {
        std::uint64_t budget;
        std::atomic<std::uint64_t> spent{0};
        std::atomic<bool> abort{false};
        std::atomic<bool> over_budget{false};
    };

    void prepare_samples();
    void prepare_prefix();
    void band(std::size_t first, std::size_t last, Scratch& scratch, std::vector<Hit>& out,
              Shared& shared) const;
    void load_planes(std::size_t first, std::size_t lines, Scratch& scratch) const;
    void window_statistics(std::size_t line, Scratch& scratch) const;
    void prefix_row(const std::uint8_t* row, Scratch& scratch) const;
    template <std::size_t Channels> void screen_row(Scratch& scratch) const;
    [[nodiscard]] bool refine(const std::uint8_t* row, const double* mean, double patch_variance,
                              std::uint64_t& work) const;

    const Screenshot& hay_;
    const Screenshot& needle_;
    const Template& tpl_;
    double wanted_;
    std::size_t hw_;
    std::size_t nw_;
    std::size_t nh_;
    std::size_t columns_;
    std::size_t rows_;
    std::size_t channels_;
    std::size_t count_;
    // Band planes hold each hay row as `channels` padded single-channel rows.
    std::size_t pitch_;
    std::size_t row_stride_;

    // Template samples by decreasing energy: plane offset, channel, weight.
    std::vector<std::size_t> offset_;
    std::vector<std::uint8_t> channel_of_;
    std::vector<double> weight_;
    // Refinement checkpoints k: required correlation of the first k samples,
    // and their rounding slack (both scaled as the covariance).
    std::vector<std::size_t> checkpoint_;
    std::vector<double> checkpoint_reach_;
    std::vector<double> checkpoint_slack_;
    // Rounding slack of Template::score and of the template's mean.
    double fixed_slack_{0.0};

    // SIMD prefix: sample pairs with packed int16 weights.
    std::size_t prefix_{0};
    std::vector<std::size_t> pair_offset_;
    std::vector<std::int32_t> pair_weight_; // 4 copies per pair
    double prefix_mean_weight_[3]{0.0, 0.0, 0.0}; // sum of the prefix weights / count
    double prefix_unscale_{1.0};
    double prefix_slack_{0.0};
    double prefix_reach_{0.0}; // reach^2 * variance / count
};

// Required correlation after removing the energy `rest` (<= 0: no rejection).
[[nodiscard]] double reach_after(double wanted, double rest, double variance) {
    return wanted - kBoundMargin - std::sqrt(rest / variance);
}

void CorrelationSearch::prepare_samples() {
    const std::size_t n = count_ * channels_;
    std::vector<std::pair<double, std::uint32_t>> order(n);
    for (std::size_t s = 0; s < n; ++s) {
        const double a = tpl_.centered[s / count_][s % count_];
        order[s] = {-(a * a), static_cast<std::uint32_t>(s)};
    }
    std::sort(order.begin(), order.end());
    offset_.resize(n);
    channel_of_.resize(n);
    weight_.resize(n);
    for (std::size_t k = 0; k < n; ++k) {
        const std::size_t channel = order[k].second / count_;
        const std::size_t i = order[k].second % count_;
        offset_[k] = (i / nw_) * row_stride_ + channel * pitch_ + i % nw_;
        channel_of_[k] = static_cast<std::uint8_t>(channel);
        weight_[k] = tpl_.centered[channel][i];
    }
    std::vector<double> rest(n + 1, 0.0);
    for (std::size_t k = n; k-- > 0;) {
        rest[k] = rest[k + 1] + weight_[k] * weight_[k];
    }
    // Template::score accumulates count*channels terms (h - mean) * a with
    // |h - mean| <= 255; its rounding error stays below (terms + 3) u per term.
    // The centred template sums to e_c instead of zero, which moves the
    // covariance by at most 255 |e_c|; e_c itself is known to within count*u.
    double total = 0.0;
    for (const double a : weight_) {
        total += std::fabs(a);
    }
    double slack = 2.0 * static_cast<double>(n + 3) * kUnitRoundoff * 255.0 * total;
    for (std::size_t channel = 0; channel < channels_; ++channel) {
        double sum = 0.0;
        double absolute = 0.0;
        for (const double a : tpl_.centered[channel]) {
            sum += a;
            absolute += std::fabs(a);
        }
        slack += 255.0 * (std::fabs(sum) +
                          2.0 * static_cast<double>(count_ + 1) * kUnitRoundoff * absolute);
    }
    fixed_slack_ = slack * (1.0 + 1e-6) + 1e-300;
    // Checkpoints at 32, then doubling, and the full template. The double sum
    // of k terms (h - mean) a errs by at most (k + 2) u 255 sum|a| plus the
    // rounding of the mean.
    double magnitude = 0.0;
    std::size_t next = 32;
    for (std::size_t k = 0; k <= n; ++k) {
        if (k == std::min(next, n)) {
            checkpoint_.push_back(k);
            checkpoint_reach_.push_back(reach_after(wanted_, rest[k], tpl_.variance));
            checkpoint_slack_.push_back(fixed_slack_ + 2.0 * static_cast<double>(k + 6) *
                                                           kUnitRoundoff * 255.0 * magnitude);
            next = std::max(2 * k, k + 32);
        }
        if (k < n) {
            magnitude += std::fabs(weight_[k]);
        }
    }
    // The SIMD prefix: the shortest one after which a random window is very
    // unlikely to survive (about three standard deviations of the partial
    // correlation), at most kMaxPrefix samples.
    const std::size_t limit = std::min(n, kMaxPrefix) & ~std::size_t{1};
    for (std::size_t k = 2; k <= limit; k += 2) {
        const double rho = std::sqrt(rest[k] / tpl_.variance);
        const double spread = std::sqrt(std::max(0.0, 1.0 - rho * rho) / static_cast<double>(n));
        const double reach = reach_after(wanted_, rest[k], tpl_.variance);
        if (reach >= 3.0 * spread + 0.002 || k == limit) {
            if (reach > 0.0) {
                prefix_ = k;
                prefix_reach_ = reach * reach * tpl_.variance / static_cast<double>(count_);
            }
            break;
        }
    }
}

void CorrelationSearch::prepare_prefix() {
    if (prefix_ == 0) {
        return;
    }
    const double scale = static_cast<double>(kQuantMax) / std::fabs(weight_[0]);
    prefix_unscale_ = 1.0 / scale;
    double quantization = 0.0;
    double magnitude = 0.0;
    double channel_weight[3]{0.0, 0.0, 0.0};
    std::vector<std::int32_t> q(prefix_);
    for (std::size_t k = 0; k < prefix_; ++k) {
        q[k] = std::clamp(static_cast<std::int32_t>(std::lround(weight_[k] * scale)), -kQuantMax,
                          kQuantMax);
        quantization += std::fabs(weight_[k] - static_cast<double>(q[k]) / scale);
        magnitude += std::fabs(weight_[k]);
        channel_weight[channel_of_[k]] += weight_[k];
    }
    for (std::size_t channel = 0; channel < channels_; ++channel) {
        prefix_mean_weight_[channel] = channel_weight[channel] / static_cast<double>(count_);
    }
    // sum_P h a = sum_P h q / scale + sum_P h (a - q / scale) with |h| <= 255;
    // the second term and the roundings of the double evaluation are slack.
    prefix_slack_ = fixed_slack_ + 255.0 * quantization * (1.0 + 1e-6) +
                    1e-9 * 255.0 * magnitude + 1e-9;
    for (std::size_t p = 0; p < prefix_ / 2; ++p) {
        pair_offset_.push_back(offset_[2 * p]);
        pair_offset_.push_back(offset_[2 * p + 1]);
        const auto packed = static_cast<std::int32_t>(
            static_cast<std::uint32_t>(static_cast<std::uint16_t>(q[2 * p])) |
            (static_cast<std::uint32_t>(static_cast<std::uint16_t>(q[2 * p + 1])) << 16));
        for (int lane = 0; lane < 4; ++lane) {
            pair_weight_.push_back(packed);
        }
    }
}

// RGB to three planes, 16 pixels per step with SSSE3 byte shuffles.
__attribute__((target("ssse3"))) void deinterleave_ssse3(const std::uint8_t* source,
                                                        std::uint8_t* red, std::uint8_t* green,
                                                        std::uint8_t* blue, std::size_t width) {
    // mask[channel][part][j]: byte of input part `part` holding channel `channel` of pixel j.
    static const auto masks = [] {
        std::array<std::array<std::array<std::int8_t, 16>, 3>, 3> m{};
        for (std::size_t channel = 0; channel < 3; ++channel) {
            for (std::size_t part = 0; part < 3; ++part) {
                for (std::size_t j = 0; j < 16; ++j) {
                    const std::size_t byte = 3 * j + channel;
                    m[channel][part][j] =
                        byte / 16 == part ? static_cast<std::int8_t>(byte % 16) : std::int8_t{-128};
                }
            }
        }
        return m;
    }();
    std::uint8_t* out[3] = {red, green, blue};
    std::size_t x = 0;
    for (; x + 16 <= width; x += 16) {
        const std::uint8_t* p = source + 3 * x;
        const __m128i in[3] = {_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32))};
        for (std::size_t channel = 0; channel < 3; ++channel) {
            __m128i v = _mm_setzero_si128();
            for (std::size_t part = 0; part < 3; ++part) {
                v = _mm_or_si128(v, _mm_shuffle_epi8(in[part], _mm_loadu_si128(reinterpret_cast<const __m128i*>(
                                                                   masks[channel][part].data()))));
            }
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out[channel] + x), v);
        }
    }
    for (; x < width; ++x) {
        red[x] = source[3 * x];
        green[x] = source[3 * x + 1];
        blue[x] = source[3 * x + 2];
    }
}

void CorrelationSearch::load_planes(std::size_t first, std::size_t lines, Scratch& scratch) const {
    static const bool ssse3 = __builtin_cpu_supports("ssse3") != 0;
    scratch.planes.resize(lines * row_stride_); // padding values only reach unused windows
    const std::uint8_t* rgb = hay_.pixels().data() + first * hw_ * 3;
    std::uint8_t* planes = scratch.planes.data();
    const std::size_t width = hw_;
    for (std::size_t line = 0; line < lines; ++line) {
        const std::uint8_t* __restrict source = rgb + line * width * 3;
        std::uint8_t* __restrict red = planes + line * row_stride_;
        if (tpl_.gray) {
            for (std::size_t x = 0; x < width; ++x) {
                red[x] = luma(source + 3 * x);
            }
            continue;
        }
        std::uint8_t* __restrict green = red + pitch_;
        std::uint8_t* __restrict blue = green + pitch_;
        if (ssse3) {
            deinterleave_ssse3(source, red, green, blue, width);
            continue;
        }
        for (std::size_t x = 0; x < width; ++x) {
            red[x] = source[3 * x];
            green[x] = source[3 * x + 1];
            blue[x] = source[3 * x + 2];
        }
    }
}

// Adds row `added` to the column sums and squares and removes row `gone`,
// 16 columns per step (up to the padded pitch).
void update_columns(const std::uint8_t* added, const std::uint8_t* gone, std::int32_t* sum,
                    std::int32_t* square, std::size_t width) {
    const __m128i zero = _mm_setzero_si128();
    const __m128i plus_minus = _mm_set_epi16(-1, 1, -1, 1, -1, 1, -1, 1);
    for (std::size_t x = 0; x < width; x += 16) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(added + x));
        const __m128i g = _mm_loadu_si128(reinterpret_cast<const __m128i*>(gone + x));
        const __m128i a16[2] = {_mm_unpacklo_epi8(a, zero), _mm_unpackhi_epi8(a, zero)};
        const __m128i g16[2] = {_mm_unpacklo_epi8(g, zero), _mm_unpackhi_epi8(g, zero)};
        for (std::size_t half = 0; half < 2; ++half) {
            const __m128i negative = _mm_sub_epi16(zero, g16[half]);
            // (a, g) pairs times (1, -1) and times (a, -g).
            const __m128i pairs[2] = {_mm_unpacklo_epi16(a16[half], g16[half]),
                                      _mm_unpackhi_epi16(a16[half], g16[half])};
            const __m128i signed_pairs[2] = {_mm_unpacklo_epi16(a16[half], negative),
                                             _mm_unpackhi_epi16(a16[half], negative)};
            for (std::size_t quarter = 0; quarter < 2; ++quarter) {
                const std::size_t at = x + 8 * half + 4 * quarter;
                auto* s = reinterpret_cast<__m128i*>(sum + at);
                auto* q = reinterpret_cast<__m128i*>(square + at);
                _mm_storeu_si128(s, _mm_add_epi32(_mm_loadu_si128(s),
                                                  _mm_madd_epi16(pairs[quarter], plus_minus)));
                _mm_storeu_si128(q, _mm_add_epi32(_mm_loadu_si128(q),
                                                  _mm_madd_epi16(pairs[quarter], signed_pairs[quarter])));
            }
        }
    }
}

// Column sums over the window height and their sliding sums along the row.
void CorrelationSearch::window_statistics(std::size_t line, Scratch& scratch) const {
    const std::uint8_t* planes = scratch.planes.data();
    const std::size_t stride = columns_ + kBlock;
    for (std::size_t channel = 0; channel < channels_; ++channel) {
        std::int32_t* sum = scratch.column_sum.data() + channel * pitch_;
        std::int32_t* square = scratch.column_square.data() + channel * pitch_;
        const std::uint8_t* plane = planes + channel * pitch_;
        if (line == 0) {
            std::fill(sum, sum + pitch_, 0);
            std::fill(square, square + pitch_, 0);
            for (std::size_t y = 0; y < nh_; ++y) {
                update_columns(plane + y * row_stride_, scratch.zeros.data(), sum, square, hw_);
            }
        } else {
            const std::uint8_t* gone = plane + (line - 1) * row_stride_;
            update_columns(gone + nh_ * row_stride_, gone, sum, square, hw_);
        }
        // Window sums, four windows per step: W[x] = W[x - 4] + quad[x + nw - 4]
        // - quad[x - 4] with quad[i] the sum of columns i..i+3. Modular uint32
        // arithmetic is exact because every window sum fits (kMaxSearchPixels).
        std::int32_t* quad_sum = scratch.quad_sum.data();
        std::uint32_t* quad_square = scratch.quad_square.data();
        const auto column = [](const void* p) { return _mm_loadu_si128(static_cast<const __m128i*>(p)); };
        for (std::size_t i = 0; i < hw_ + 4; i += 4) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(quad_sum + i),
                             _mm_add_epi32(_mm_add_epi32(column(sum + i), column(sum + i + 1)),
                                           _mm_add_epi32(column(sum + i + 2), column(sum + i + 3))));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(quad_square + i),
                             _mm_add_epi32(_mm_add_epi32(column(square + i), column(square + i + 1)),
                                           _mm_add_epi32(column(square + i + 2), column(square + i + 3))));
        }
        std::int32_t* wsum = scratch.window_sum.data() + channel * stride;
        std::uint32_t* wsquare = scratch.window_square.data() + channel * stride;
        for (std::size_t x = 0; x < 4; ++x) {
            std::uint32_t s = 0;
            std::uint32_t q = 0;
            for (std::size_t k = 0; k < nw_; ++k) {
                s += static_cast<std::uint32_t>(sum[x + k]);
                q += static_cast<std::uint32_t>(square[x + k]);
            }
            wsum[x] = static_cast<std::int32_t>(s);
            wsquare[x] = q;
        }
        __m128i s = column(wsum);
        __m128i q = column(wsquare);
        for (std::size_t x = 4; x < columns_; x += 4) {
            s = _mm_add_epi32(s, _mm_sub_epi32(column(quad_sum + x + nw_ - 4), column(quad_sum + x - 4)));
            q = _mm_add_epi32(q, _mm_sub_epi32(column(quad_square + x + nw_ - 4), column(quad_square + x - 4)));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(wsum + x), s);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(wsquare + x), q);
        }
    }
}

// sum over the prefix of h * q for the windows of one row, kBlock at a time.
void CorrelationSearch::prefix_row(const std::uint8_t* row, Scratch& scratch) const {
    const __m128i zero = _mm_setzero_si128();
    const std::size_t pairs = prefix_ / 2;
    const std::size_t* offsets = pair_offset_.data();
    const std::int32_t* weights = pair_weight_.data();
    std::int32_t* out = scratch.prefix.data();
    for (std::size_t x = 0; x < columns_; x += kBlock) {
        __m128i a0 = zero;
        __m128i a1 = zero;
        __m128i a2 = zero;
        __m128i a3 = zero;
        const std::uint8_t* base = row + x;
        for (std::size_t p = 0; p < pairs; ++p) {
            const __m128i first =
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + offsets[2 * p]));
            const __m128i second =
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + offsets[2 * p + 1]));
            const __m128i weight = _mm_loadu_si128(reinterpret_cast<const __m128i*>(weights + 4 * p));
            const __m128i low = _mm_unpacklo_epi8(first, second);
            const __m128i high = _mm_unpackhi_epi8(first, second);
            a0 = _mm_add_epi32(a0, _mm_madd_epi16(_mm_unpacklo_epi8(low, zero), weight));
            a1 = _mm_add_epi32(a1, _mm_madd_epi16(_mm_unpackhi_epi8(low, zero), weight));
            a2 = _mm_add_epi32(a2, _mm_madd_epi16(_mm_unpacklo_epi8(high, zero), weight));
            a3 = _mm_add_epi32(a3, _mm_madd_epi16(_mm_unpackhi_epi8(high, zero), weight));
        }
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + x), a0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + x + 4), a1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + x + 8), a2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + x + 12), a3);
    }
}

// Collects the windows of one row that the prefix bound cannot reject, two
// windows per SSE2 step. Every product is an integer below 2^53, so the
// numerator (count * pv) is exact and zero exactly for constant windows.
template <std::size_t Channels> void CorrelationSearch::screen_row(Scratch& scratch) const {
    const std::size_t stride = columns_ + kBlock;
    const __m128d count = _mm_set1_pd(static_cast<double>(count_));
    const __m128d unscale = _mm_set1_pd(prefix_unscale_);
    const __m128d slack = _mm_set1_pd(prefix_slack_);
    const __m128d reach = _mm_set1_pd(prefix_reach_);
    const __m128d zero = _mm_setzero_pd();
    const __m128d ones = _mm_castsi128_pd(_mm_set1_epi32(-1));
    // Template::score is exactly 0 for constant windows.
    const __m128d flat_keep = wanted_ <= kBoundMargin ? ones : zero;
    const __m128d always = prefix_ == 0 ? ones : zero;
    __m128d weight[Channels];
    const std::int32_t* sum[Channels];
    const std::uint32_t* square[Channels];
    // uint32 to double: flip the sign bit, convert as int32, add 2^31 back.
    const __m128i sign = _mm_set1_epi32(std::numeric_limits<std::int32_t>::min());
    const __m128d offset = _mm_set1_pd(2147483648.0);
    for (std::size_t c = 0; c < Channels; ++c) {
        weight[c] = _mm_set1_pd(prefix_mean_weight_[c]);
        sum[c] = scratch.window_sum.data() + c * stride;
        square[c] = scratch.window_square.data() + c * stride;
    }
    const std::int32_t* prefix = scratch.prefix.data();
    auto& survivors = scratch.survivors;
    survivors.clear();
    for (std::size_t x = 0; x < columns_; x += 2) {
        __m128d numerator = zero;
        __m128d mean_term = zero;
        for (std::size_t c = 0; c < Channels; ++c) {
            const __m128d s =
                _mm_cvtepi32_pd(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(sum[c] + x)));
            const __m128d q = _mm_add_pd(
                _mm_cvtepi32_pd(_mm_xor_si128(
                    _mm_loadl_epi64(reinterpret_cast<const __m128i*>(square[c] + x)), sign)),
                offset);
            numerator = _mm_add_pd(numerator, _mm_sub_pd(_mm_mul_pd(q, count), _mm_mul_pd(s, s)));
            mean_term = _mm_add_pd(mean_term, _mm_mul_pd(s, weight[c]));
        }
        const __m128d acc =
            _mm_cvtepi32_pd(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(prefix + x)));
        const __m128d top = _mm_add_pd(_mm_sub_pd(_mm_mul_pd(acc, unscale), mean_term), slack);
        const __m128d bound = _mm_or_pd(
            always, _mm_and_pd(_mm_cmpge_pd(top, zero),
                               _mm_cmpge_pd(_mm_mul_pd(top, top), _mm_mul_pd(reach, numerator))));
        const __m128d flat = _mm_cmpeq_pd(numerator, zero);
        const int keep = _mm_movemask_pd(
            _mm_or_pd(_mm_and_pd(flat, flat_keep), _mm_andnot_pd(flat, bound)));
        if (keep == 0) {
            continue;
        }
        if ((keep & 1) != 0) {
            survivors.push_back(static_cast<std::uint32_t>(x));
        }
        if ((keep & 2) != 0 && x + 1 < columns_) {
            survivors.push_back(static_cast<std::uint32_t>(x + 1));
        }
    }
}

// Exact double partial sums over growing prefixes; true unless a bound rejects.
bool CorrelationSearch::refine(const std::uint8_t* row, const double* mean, double patch_variance,
                               std::uint64_t& work) const {
    double partial = 0.0;
    std::size_t k = 0;
    for (std::size_t c = 0; c < checkpoint_.size(); ++c) {
        const std::size_t end = checkpoint_[c];
        for (; k < end; ++k) {
            partial += (static_cast<double>(row[offset_[k]]) - mean[channel_of_[k]]) * weight_[k];
        }
        const double reach = checkpoint_reach_[c];
        if (end <= prefix_ || reach <= 0.0) {
            continue; // the SIMD prefix already passed this bound
        }
        const double top = partial + checkpoint_slack_[c];
        if (top < 0.0 || top * top < reach * reach * tpl_.variance * patch_variance) {
            work += k;
            return false;
        }
    }
    work += k;
    return true;
}

void CorrelationSearch::band(std::size_t first, std::size_t last, Scratch& scratch,
                             std::vector<Hit>& out, Shared& shared) const {
    load_planes(first, last - first + nh_ - 1, scratch);
    const std::size_t stride = columns_ + kBlock;
    scratch.column_sum.resize(channels_ * pitch_);
    scratch.column_square.resize(channels_ * pitch_);
    scratch.window_sum.resize(channels_ * stride);
    scratch.window_square.resize(channels_ * stride);
    scratch.prefix.resize(stride);
    scratch.quad_sum.resize(pitch_);
    scratch.quad_square.resize(pitch_);
    scratch.zeros.assign(pitch_, 0);
    const double inverse_count = 1.0 / static_cast<double>(count_);
    const auto count = static_cast<std::int64_t>(count_);
    for (std::size_t y = first; y < last; ++y) {
        if (shared.abort.load(std::memory_order_relaxed)) {
            return;
        }
        const std::size_t line = y - first;
        window_statistics(line, scratch);
        const std::uint8_t* row = scratch.planes.data() + line * row_stride_;
        if (prefix_ != 0) {
            prefix_row(row, scratch);
        }
        if (channels_ == 3) {
            screen_row<3>(scratch);
        } else {
            screen_row<1>(scratch);
        }
        std::uint64_t work = 0;
        for (const std::uint32_t x : scratch.survivors) {
            double mean[3];
            std::int64_t numerator = 0;
            for (std::size_t c = 0; c < channels_; ++c) {
                const std::int64_t s = scratch.window_sum[c * stride + x];
                numerator += static_cast<std::int64_t>(scratch.window_square[c * stride + x]) * count -
                             s * s;
                mean[c] = static_cast<double>(s) * inverse_count;
            }
            if (numerator != 0 &&
                !refine(row + x, mean, static_cast<double>(numerator) * inverse_count, work)) {
                continue;
            }
            work += offset_.size();
            const Template::Score score = tpl_.score(hay_, needle_, x, y);
            if (score.value + 1e-12 >= wanted_) {
                out.push_back({x, y, score});
            }
        }
        if (work != 0 && shared.spent.fetch_add(work, std::memory_order_relaxed) + work > shared.budget) {
            shared.over_budget.store(true);
            shared.abort.store(true);
            return;
        }
    }
}

std::optional<std::vector<CorrelationSearch::Hit>> CorrelationSearch::run(
    std::uint64_t budget, const LocateCheck& check) const {
    // Threads pay off only for searches of a few hundred microseconds. Bands
    // span at least 32 rows and twice the template height (which each band
    // re-reads), one band or a few per thread.
    const double work = static_cast<double>(columns_) * static_cast<double>(rows_) *
                        (static_cast<double>(prefix_) + 48.0 * static_cast<double>(channels_));
    const std::size_t least = std::max<std::size_t>(32, 2 * nh_);
    const std::size_t wanted =
        work < 4e6 ? 0
                   : std::min<std::size_t>({std::max(1U, std::thread::hardware_concurrency()) - 1,
                                            std::max<std::size_t>(rows_ / least, 1) - 1,
                                            HelperPool::kMaxHelpers});
    const std::size_t rounds = std::max<std::size_t>(rows_ / ((wanted + 1) * least), 1);
    const std::size_t band_rows = (rows_ + (wanted + 1) * rounds - 1) / ((wanted + 1) * rounds);
    const std::size_t bands = (rows_ + band_rows - 1) / band_rows;
    Shared shared;
    shared.budget = budget;
    std::atomic<std::size_t> next{0};
    std::mutex mutex;
    std::vector<Hit> hits;
    std::exception_ptr failure;
    const auto drain = [&](bool poll) {
        ScratchLease borrowed;
        Scratch& scratch = borrowed.get();
        std::vector<Hit> local;
        for (;;) {
            if (poll && check) {
                check();
            }
            const std::size_t index = next.fetch_add(1);
            if (index >= bands || shared.abort.load()) {
                break;
            }
            const std::size_t first = index * band_rows;
            band(first, std::min(rows_, first + band_rows), scratch, local, shared);
        }
        const std::lock_guard<std::mutex> lock(mutex);
        hits.insert(hits.end(), local.begin(), local.end());
    };
    const std::function<void()> helper = [&]() noexcept {
        try {
            drain(false);
        } catch (...) {
            const std::lock_guard<std::mutex> lock(mutex);
            if (!failure) {
                failure = std::current_exception();
            }
            shared.abort.store(true);
        }
    };
    HelperPool& pool = HelperPool::instance();
    std::unique_lock<std::mutex> lease(pool.lease(), std::defer_lock);
    std::size_t helpers = 0;
    if (wanted != 0 && lease.try_lock()) {
        helpers = pool.reserve(wanted);
        if (helpers != 0) {
            pool.start(helpers, &helper);
        }
    }
    // The helpers use this frame until they finish, also when check() throws.
    const auto join = [&] {
        while (helpers != 0 && !pool.finished_within(std::chrono::milliseconds(2))) {
        }
    };
    try {
        drain(true);
        while (helpers != 0 && !pool.finished_within(std::chrono::milliseconds(2))) {
            if (check) {
                check();
            }
        }
    } catch (...) {
        shared.abort.store(true);
        join();
        throw;
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (shared.over_budget.load()) {
        return std::nullopt;
    }
    return hits;
}

// The FFT search proposed windows by `approximate + 1e-8 >= threshold` and
// kept those whose direct score passes. The FFT correlation differs from the
// direct covariance by rounding only, far below kFftTolerance * 255 * sum|a|
// (the largest possible correlation). A window whose direct covariance
// clears the proposal test by that margin is proposed for certain; for the
// rare remaining windows the tile's FFT correlation is replayed exactly.
constexpr double kFftTolerance = 1e-6;

class FftProposals {
  public:
    FftProposals(const Screenshot& hay, const Screenshot& needle, const Template& tpl)
        : tpl_(tpl), tiles_(hay, needle, tpl) {
        double magnitude = 0.0;
        for (const auto& plane : tpl.centered) {
            for (const double a : plane) {
                magnitude += std::fabs(a);
            }
        }
        tolerance_ = kFftTolerance * 255.0 * magnitude;
    }

    [[nodiscard]] bool proposed(std::size_t x, std::size_t y, const Template::Score& score,
                                double wanted, const LocateCheck& check) {
        const double patch_variance = score.patch_variance;
        if (!(patch_variance > 1e-9)) {
            return 0.0 + 1e-8 >= wanted; // the FFT search's approximate score is 0 here
        }
        const double scale = std::sqrt(tpl_.variance * patch_variance);
        if ((score.covariance - tolerance_) / scale - 1e-12 + 1e-8 >= wanted) {
            return true;
        }
        const double approximate = correlation(x, y, check) / scale;
        return approximate + 1e-8 >= wanted;
    }

  private:
    [[nodiscard]] double correlation(std::size_t x, std::size_t y, const LocateCheck& check) {
        const std::size_t tx = x / tiles_.step_x() * tiles_.step_x();
        const std::size_t ty = y / tiles_.step_y() * tiles_.step_y();
        auto& accumulator = cache_[{tx, ty}];
        if (accumulator.empty()) {
            if (!spectra_ready_) {
                tiles_.prepare_spectra(check);
                spectra_ready_ = true;
            }
            tiles_.correlate(tx, ty, accumulator, scratch_);
        }
        return accumulator[(y - ty) * tiles_.side() + (x - tx)].real();
    }

    const Template& tpl_;
    FftTiles tiles_;
    double tolerance_{0.0};
    bool spectra_ready_{false};
    std::vector<FftTiles::Complex> scratch_;
    std::map<std::pair<std::size_t, std::size_t>, std::vector<FftTiles::Complex>> cache_;
};

[[nodiscard]] Candidate candidate_at(std::size_t x, std::size_t y, const Screenshot& needle,
                                     double score) {
    return {Rect{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y),
                 static_cast<std::int32_t>(needle.width()), static_cast<std::int32_t>(needle.height())},
            score};
}

// The windows the direct scorer accepts. With `fft` the proposal test of the
// tiled FFT search applies as well, and the FFT search itself runs when the
// exact search would cost more.
[[nodiscard]] std::vector<Candidate> correlation_candidates(const Screenshot& hay,
                                                            const Screenshot& needle,
                                                            const Template& tpl, float threshold,
                                                            bool fft, const LocateCheck& check) {
    std::uint64_t budget = std::numeric_limits<std::uint64_t>::max();
    if (fft) {
        if (!CorrelationSearch::supports(needle)) {
            return fft_candidates(hay, needle, tpl, threshold, check);
        }
        // Template samples worth the FFT search: a 2-D transform of n points
        // per channel and tile plus the inverse, about n log2(n) each.
        const FftTiles geometry(hay, needle, tpl);
        const std::uint64_t columns = hay.width() - needle.width() + 1;
        const std::uint64_t rows = hay.height() - needle.height() + 1;
        const std::uint64_t tiles = ((columns + geometry.step_x() - 1) / geometry.step_x()) *
                                    ((rows + geometry.step_y() - 1) / geometry.step_y());
        const std::uint64_t points = geometry.side() * geometry.side();
        budget = tiles * (tpl.channels + 1) * points *
                 static_cast<std::uint64_t>(std::bit_width(points));
    }
    const double wanted = static_cast<double>(threshold);
    const CorrelationSearch search(hay, needle, tpl, wanted);
    const auto hits = search.run(budget, check);
    if (!hits) {
        return fft_candidates(hay, needle, tpl, threshold, check);
    }
    std::vector<Candidate> found;
    found.reserve(hits->size());
    std::optional<FftProposals> proposals;
    if (fft) {
        proposals.emplace(hay, needle, tpl);
    }
    for (std::size_t i = 0; i < hits->size(); ++i) {
        const auto& hit = (*hits)[i];
        if (i % 4096 == 0 && check) {
            check();
        }
        if (!proposals || proposals->proposed(hit.x, hit.y, hit.score, wanted, check)) {
            found.push_back(candidate_at(hit.x, hit.y, needle, hit.score.value));
        }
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
        throw Error(ErrorCode::Io, win32::os_error_text(GetLastError()));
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

// Calls visit(x) in increasing x for every pixel x < count of `row` (packed
// with `channels` bytes per pixel) equal to `key`, until visit returns false.
// SSE2 compares 16 pixels at a time.
template <typename Visit>
void for_each_key(const std::uint8_t* row, std::size_t count, std::size_t channels,
                  std::uint32_t key, Visit&& visit) {
    std::size_t x = 0;
    if (channels == 3) {
        // Byte j of a 16-pixel block belongs to channel j % 3.
        alignas(16) std::uint8_t pattern[48];
        for (std::size_t j = 0; j < 48; ++j) {
            pattern[j] = static_cast<std::uint8_t>(key >> (8 * (j % 3)));
        }
        const __m128i p0 = _mm_load_si128(reinterpret_cast<const __m128i*>(pattern));
        const __m128i p1 = _mm_load_si128(reinterpret_cast<const __m128i*>(pattern + 16));
        const __m128i p2 = _mm_load_si128(reinterpret_cast<const __m128i*>(pattern + 32));
        constexpr std::uint64_t kPixelStarts = 0x249249249249ULL; // bits 0, 3, ..., 45
        for (; x + 16 <= count; x += 16) {
            const std::uint8_t* p = row + 3 * x;
            const auto m0 = static_cast<std::uint32_t>(_mm_movemask_epi8(
                _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), p0)));
            const auto m1 = static_cast<std::uint32_t>(_mm_movemask_epi8(
                _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)), p1)));
            const auto m2 = static_cast<std::uint32_t>(_mm_movemask_epi8(
                _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32)), p2)));
            const std::uint64_t m = m0 | (static_cast<std::uint64_t>(m1) << 16) |
                                    (static_cast<std::uint64_t>(m2) << 32);
            for (std::uint64_t z = m & (m >> 1) & (m >> 2) & kPixelStarts; z != 0; z &= z - 1) {
                if (!visit(x + static_cast<std::size_t>(std::countr_zero(z)) / 3)) {
                    return;
                }
            }
        }
    } else {
        const __m128i p0 = _mm_set1_epi8(static_cast<char>(key));
        for (; x + 16 <= count; x += 16) {
            auto m = static_cast<std::uint32_t>(_mm_movemask_epi8(
                _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x)), p0)));
            for (; m != 0; m &= m - 1) {
                if (!visit(x + static_cast<std::size_t>(std::countr_zero(m)))) {
                    return;
                }
            }
        }
    }
    for (; x < count; ++x) {
        std::uint32_t k = 0;
        for (std::size_t c = 0; c < channels; ++c) {
            k |= static_cast<std::uint32_t>(row[x * channels + c]) << (8 * c);
        }
        if (k == key && !visit(x)) {
            return;
        }
    }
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
        const std::uint8_t* anchor_row = hay_plane.data() + ((y + anchor_y) * hw + anchor_x) * channels;
        for_each_key(anchor_row, columns, channels, anchor_key, [&](std::size_t x) {
            bool same = true;
            for (std::size_t n = 0; n < nh && same; ++n) {
                const std::size_t ny = (anchor_y + n) % nh;
                same = std::equal(needle_plane.begin() + static_cast<std::ptrdiff_t>(ny * needle_stride),
                                  needle_plane.begin() + static_cast<std::ptrdiff_t>((ny + 1) * needle_stride),
                                  hay_plane.begin() +
                                      static_cast<std::ptrdiff_t>((y + ny) * hay_stride + x * channels));
            }
            if (!same) {
                return true;
            }
            const Rect hit{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y),
                           static_cast<std::int32_t>(nw), static_cast<std::int32_t>(nh)};
            // Exact hits have equal scores. The first survives in raster order,
            // so the first hit it does not suppress settles ambiguity.
            if (stop_when_ambiguous && !hits.empty() && iou(hits.front(), hit) > kOverlapThreshold) {
                return true;
            }
            hits.push_back(hit);
            return !(stop_when_ambiguous && hits.size() == 2);
        });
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
    } else if (!tpl.flat && CorrelationSearch::supports(needle)) {
        found = correlation_candidates(haystack, needle, tpl, threshold, false, check);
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
    // Same results as confidence.rs: small searches use the direct scorer, flat
    // templates compare colour distance (prefix sums), the rest keeps the
    // proposal test of the tiled FFT correlation. The SDK matcher is not used:
    // it accepts flat templates of a different colour, rejects confidence 0
    // and is several seconds slow on a full-HD window.
    if (workload <= kDirectWorkload || tpl.flat) {
        return locate_matches_reference(haystack, needle, false, *confidence, check);
    }
    return ranked(correlation_candidates(haystack, needle, tpl, *confidence, true, check), check);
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
