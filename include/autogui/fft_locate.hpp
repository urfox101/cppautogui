#ifndef AUTOGUI_FFT_LOCATE_HPP
#define AUTOGUI_FFT_LOCATE_HPP

#include "autogui/locate.hpp"
#include "autogui/types.hpp"

#include <complex>
#include <cstddef>
#include <span>
#include <vector>

namespace autogui {

[[nodiscard]] std::size_t next_pow2(std::size_t n) noexcept;

void fft_1d(std::span<std::complex<double>> data, bool inverse);

void fft_2d(std::span<std::complex<double>> data, std::size_t width, std::size_t height,
            bool inverse);

class IntegralImage {
  public:
    IntegralImage() = default;

    IntegralImage(std::span<const double> plane, std::size_t width, std::size_t height);

    [[nodiscard]] std::size_t width() const noexcept { return width_; }
    [[nodiscard]] std::size_t height() const noexcept { return height_; }

    [[nodiscard]] double sum(std::size_t x, std::size_t y, std::size_t w, std::size_t h) const;
    [[nodiscard]] double sq_sum(std::size_t x, std::size_t y, std::size_t w, std::size_t h) const;
    [[nodiscard]] double window_variance_sum(std::size_t x, std::size_t y, std::size_t w,
                                             std::size_t h) const;

  private:
    void validate_window(std::size_t x, std::size_t y, std::size_t w, std::size_t h) const;
    [[nodiscard]] double query_table(const std::vector<double>& table, std::size_t x, std::size_t y,
                                     std::size_t w, std::size_t h) const noexcept;

    std::size_t width_{0};
    std::size_t height_{0};
    std::vector<double> sum_;
    std::vector<double> sq_sum_;
};

[[nodiscard]] std::vector<Rect> locate_confidence_fft(const Screenshot& haystack,
                                                      const Screenshot& needle, bool grayscale,
                                                      double threshold,
                                                      const CheckCallback& check = {});

} // namespace autogui

#endif // AUTOGUI_FFT_LOCATE_HPP
