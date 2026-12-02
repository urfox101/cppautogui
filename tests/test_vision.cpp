#include "autogui/diff.hpp"
#include "autogui/error.hpp"
#include "autogui/locate.hpp"
#include "test_framework.hpp"

int main() {
    using namespace autogui;
    test::Runner runner;

    runner.run("diff_identical_and_changed", [] {
        auto a = Screenshot::solid(10, 10, Rgb{0, 0, 0});
        EXPECT_EQ(diff_frames(a, a, 0).ratio, 0.0);
        EXPECT_TRUE(!diff_frames(a, a, 0).bounds.has_value());

        auto b = a;
        b.set_pixel(2, 3, Rgb{255, 0, 0});
        b.set_pixel(5, 7, Rgb{0, 255, 0});
        const auto d = diff_frames(a, b, 0);
        EXPECT_NEAR(d.ratio, 0.02, 1e-12);
        EXPECT_EQ(d.bounds.value(), (Rect{2, 3, 4, 5}));
    });

    runner.run("diff_tolerance_and_size_mismatch", [] {
        auto a = Screenshot::solid(2, 2, Rgb{100, 100, 100});
        auto b = a;
        b.set_pixel(0, 0, Rgb{108, 92, 100});
        EXPECT_EQ(diff_frames(a, b, 8).ratio, 0.0);
        EXPECT_NEAR(diff_frames(a, b, 7).ratio, 0.25, 1e-12);

        bool mismatched = false;
        try {
            (void)diff_frames(a, Screenshot::solid(3, 2, Rgb{0, 0, 0}), 0);
        } catch (const Error& e) {
            mismatched = (e.code() == ErrorCode::InvalidArgument);
        }
        EXPECT_TRUE(mismatched);
    });

    runner.run("locate_exact_and_region", [] {
        auto hay = Screenshot::solid(80, 60, Rgb{10, 10, 10});
        auto needle = Screenshot::solid(4, 4, Rgb{20, 220, 40});
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                hay.set_pixel(30 + x, 25 + y, Rgb{20, 220, 40});
            }
        }
        LocateOptions opts;
        opts.region = Rect{20, 20, 30, 20};
        const auto found = locate_in(hay, needle, opts);
        EXPECT_TRUE(found.has_value());
        EXPECT_EQ(*found, (Rect{30, 25, 4, 4}));
    });

    runner.run("locate_confidence_near_match_and_flat_reject", [] {
        auto hay = Screenshot::solid(40, 30, Rgb{20, 20, 20});
        auto needle = Screenshot::solid(4, 4, Rgb{200, 200, 200});
        // Different flat color must NOT match
        LocateOptions opts;
        opts.confidence = 0.95;
        EXPECT_TRUE(!locate_in(hay, needle, opts).has_value());

        // Plant noisy near-match
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                hay.set_pixel(12 + x, 10 + y, Rgb{198, 201, 199});
            }
        }
        const auto found = locate_in(hay, needle, opts);
        EXPECT_TRUE(found.has_value());
        EXPECT_EQ(*found, (Rect{12, 10, 4, 4}));
    });

    runner.run("locate_can_be_interrupted_by_check", [] {
        auto hay = Screenshot::solid(60, 60, Rgb{0, 0, 0});
        auto needle = Screenshot::solid(4, 4, Rgb{255, 255, 255});
        bool stopped = false;
        try {
            (void)locate_all_in(hay, needle, {},
                                [] { throw Error(ErrorCode::Stopped, "emergency stop"); });
        } catch (const Error& e) {
            stopped = (e.code() == ErrorCode::Stopped);
        }
        EXPECT_TRUE(stopped);
    });

    return runner.exit_code();
}
