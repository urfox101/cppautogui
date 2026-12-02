#include <algorithm>
#include <cmath>
#include <complex>
#include <random>
#include <vector>

#include "autogui/error.hpp"
#include "autogui/fft_locate.hpp"
#include "test_framework.hpp"

int main() {
    using namespace autogui;
    test::Runner runner;

    runner.run("fft_1d_and_2d_round_trip", [] {
        std::vector<std::complex<double>> sig(16);
        for (std::size_t i = 0; i < sig.size(); ++i) {
            sig[i] = {static_cast<double>(i) * 1.5 - 3.0, static_cast<double>(i % 4)};
        }
        const auto orig = sig;
        fft_1d(sig, false);
        fft_1d(sig, true);
        for (std::size_t i = 0; i < sig.size(); ++i) {
            EXPECT_NEAR(std::abs(sig[i] - orig[i]), 0.0, 1e-9);
        }

        std::vector<std::complex<double>> mat(8 * 4);
        for (std::size_t i = 0; i < mat.size(); ++i) {
            mat[i] = {static_cast<double>((i * 7) % 13), -static_cast<double>(i % 5)};
        }
        const auto orig2d = mat;
        fft_2d(mat, 8, 4, false);
        fft_2d(mat, 8, 4, true);
        for (std::size_t i = 0; i < mat.size(); ++i) {
            EXPECT_NEAR(std::abs(mat[i] - orig2d[i]), 0.0, 1e-9);
        }
    });

    runner.run("integral_image_matches_direct_sum", [] {
        constexpr std::size_t w = 12;
        constexpr std::size_t h = 9;
        std::vector<double> plane(w * h);
        for (std::size_t i = 0; i < plane.size(); ++i) {
            plane[i] = static_cast<double>((i * 19 + 5) % 256);
        }
        IntegralImage img(plane, w, h);
        double expected_sum = 0.0;
        double expected_sq = 0.0;
        for (std::size_t y = 2; y < 7; ++y) {
            for (std::size_t x = 3; x < 10; ++x) {
                const double v = plane[y * w + x];
                expected_sum += v;
                expected_sq += v * v;
            }
        }
        EXPECT_NEAR(img.sum(3, 2, 7, 5), expected_sum, 1e-9);
        EXPECT_NEAR(img.sq_sum(3, 2, 7, 5), expected_sq, 1e-9);
    });

    runner.run("fft_locate_256x192_noisy_textured_target", [] {
        std::mt19937 rng(42);
        std::uniform_int_distribution<int> dist(0, 255);
        auto hay = Screenshot::solid(256, 192, Rgb{0, 0, 0});
        for (int y = 0; y < 192; ++y) {
            for (int x = 0; x < 256; ++x) {
                hay.set_pixel(x, y,
                              Rgb{
                                  static_cast<std::uint8_t>(dist(rng)),
                                  static_cast<std::uint8_t>(dist(rng)),
                                  static_cast<std::uint8_t>(dist(rng)),
                              });
            }
        }
        auto needle = Screenshot::solid(16, 16, Rgb{0, 0, 0});
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                const Rgb px{
                    static_cast<std::uint8_t>((x * 16 + y * 5) % 256),
                    static_cast<std::uint8_t>((y * 15 + 40) % 256),
                    static_cast<std::uint8_t>(((x ^ y) * 13) % 256),
                };
                needle.set_pixel(x, y, px);
                hay.set_pixel(113 + x, 79 + y,
                              Rgb{
                                  static_cast<std::uint8_t>(
                                      std::clamp(static_cast<int>(px.r) + ((x % 3) - 1), 0, 255)),
                                  px.g,
                                  px.b,
                              });
            }
        }
        const auto hits = locate_confidence_fft(hay, needle, false, 0.98);
        EXPECT_TRUE(!hits.empty());
        EXPECT_EQ(hits.front(), (Rect{113, 79, 16, 16}));
    });

    runner.run("fft_locate_flat_reject_and_noisy_match", [] {
        auto hay = Screenshot::solid(48, 36, Rgb{30, 30, 30});
        auto needle = Screenshot::solid(6, 6, Rgb{210, 210, 210});
        EXPECT_TRUE(locate_confidence_fft(hay, needle, false, 0.95).empty());

        for (int y = 0; y < 6; ++y) {
            for (int x = 0; x < 6; ++x) {
                hay.set_pixel(14 + x, 11 + y, Rgb{209, 211, 210});
            }
        }
        const auto hits = locate_confidence_fft(hay, needle, false, 0.95);
        EXPECT_TRUE(!hits.empty());
        EXPECT_EQ(hits.front(), (Rect{14, 11, 6, 6}));
    });

    runner.run("fft_locate_respects_cancellation", [] {
        auto hay = Screenshot::solid(64, 64, Rgb{10, 20, 30});
        auto needle = Screenshot::solid(8, 8, Rgb{40, 50, 60});
        bool stopped = false;
        try {
            (void)locate_confidence_fft(hay, needle, true, 0.9,
                                        [] { throw Error(ErrorCode::Stopped, "aborted"); });
        } catch (const Error& e) {
            stopped = (e.code() == ErrorCode::Stopped);
        }
        EXPECT_TRUE(stopped);
    });

    return runner.exit_code();
}
