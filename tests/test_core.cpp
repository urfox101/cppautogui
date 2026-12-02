#include <filesystem>

#include "autogui/backend.hpp"
#include "autogui/error.hpp"
#include "autogui/failsafe.hpp"
#include "autogui/keys.hpp"
#include "autogui/settings.hpp"
#include "autogui/stop.hpp"
#include "autogui/tween.hpp"
#include "autogui/types.hpp"
#include "test_framework.hpp"

int main() {
    using namespace autogui;
    test::Runner runner;

    runner.run("rect_center_and_region_slice", [] {
        const Rect r{10, 20, 40, 20};
        EXPECT_EQ(center(r), (Point{30, 30}));

        auto shot = Screenshot::solid(10, 8, Rgb{1, 2, 3});
        shot.set_pixel(4, 5, Rgb{200, 100, 50});
        const auto sub = shot.region(Rect{3, 4, 3, 3});
        EXPECT_EQ(sub.width(), 3U);
        EXPECT_EQ(sub.height(), 3U);
        EXPECT_EQ(sub.get_pixel(1, 1), (Rgb{200, 100, 50}));
    });

    runner.run("ppm_round_trip", [] {
        auto shot = Screenshot::solid(4, 3, Rgb{10, 20, 30});
        shot.set_pixel(2, 1, Rgb{255, 128, 0});
        const auto tmp = std::filesystem::temp_directory_path() / "cppautogui_test_core.ppm";
        shot.save_ppm(tmp);
        const auto loaded = Screenshot::load_ppm(tmp);
        std::filesystem::remove(tmp);
        EXPECT_EQ(loaded, shot);
    });

    runner.run("failsafe_corners", [] {
        const auto s = Settings::for_screen(100, 50);
        EXPECT_TRUE(failsafe::triggered(s, Point{0, 0}));
        EXPECT_TRUE(failsafe::triggered(s, Point{99, 0}));
        EXPECT_TRUE(failsafe::triggered(s, Point{0, 49}));
        EXPECT_TRUE(failsafe::triggered(s, Point{99, 49}));
        EXPECT_TRUE(!failsafe::triggered(s, Point{1, 1}));

        bool caught = false;
        try {
            failsafe::check(s, Point{0, 0});
        } catch (const Error& e) {
            caught = (e.code() == ErrorCode::FailSafe);
        }
        EXPECT_TRUE(caught);
    });

    runner.run("stop_latch_trip_and_arm", [] {
        stop::StopLatch latch;
        latch.arm();
        latch.arm();  // idempotent
        EXPECT_TRUE(!latch.tripped());
        latch.trip();
        EXPECT_TRUE(latch.tripped());
        bool stopped = false;
        try {
            latch.check();
        } catch (const Error& e) {
            stopped = (e.code() == ErrorCode::Stopped);
        }
        EXPECT_TRUE(stopped);
    });

    runner.run("tweens_boundaries_and_monotonicity", [] {
        EXPECT_NEAR(tweens::linear(0.5), 0.5, 1e-12);
        EXPECT_NEAR(tweens::ease_in_quad(0.0), 0.0, 1e-12);
        EXPECT_NEAR(tweens::ease_in_quad(1.0), 1.0, 1e-12);
        EXPECT_NEAR(tweens::ease_out_quad(0.5), 0.75, 1e-12);
        EXPECT_NEAR(tweens::ease_in_out_cubic(0.5), 0.5, 1e-12);
        EXPECT_NEAR(tweens::linear(-1.0), 0.0, 1e-12);
        EXPECT_NEAR(tweens::linear(2.0), 1.0, 1e-12);
    });

    runner.run("keys_normalization", [] {
        EXPECT_EQ(keys::normalize("Enter").value(), "enter");
        EXPECT_EQ(keys::normalize("cmd").value(), "meta");
        EXPECT_EQ(keys::normalize(" ").value(), "space");
        EXPECT_EQ(keys::normalize("\n").value(), "enter");
        EXPECT_TRUE(!keys::normalize("not-a-real-key").has_value());
    });

    runner.run("fake_backend_records_events", [] {
        FakeBackend fake(200, 100);
        fake.move_mouse(Point{15, 25});
        fake.button(MouseButton::Left, true);
        fake.button(MouseButton::Left, false);
        fake.key("ctrl", true);
        fake.key("ctrl", false);
        const auto ev = fake.events();
        EXPECT_EQ(ev.size(), 5U);
        EXPECT_EQ(ev[0], "move 15,25");
        EXPECT_EQ(ev[3], "ctrl down");
        EXPECT_EQ(ev[4], "ctrl up");
    });

    return runner.exit_code();
}
