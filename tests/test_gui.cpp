#include "autogui/autogui.hpp"
#include "test_framework.hpp"

int main() {
    using namespace autogui;
    test::Runner runner;

    runner.run("click_and_hotkey_order", [] {
        auto fake = std::make_unique<FakeBackend>(200, 100);
        auto* raw = fake.get();
        AutoGui gui(std::move(fake));
        gui.settings_mut().pause = std::chrono::milliseconds{0};

        gui.click();
        gui.hotkey({"ctrl", "shift", "s"});
        const auto ev = raw->events();
        EXPECT_EQ(ev.size(), 8U);
        EXPECT_EQ(ev[0], "button Left down");
        EXPECT_EQ(ev[1], "button Left up");
        EXPECT_EQ(ev[2], "ctrl down");
        EXPECT_EQ(ev[3], "shift down");
        EXPECT_EQ(ev[4], "s down");
        EXPECT_EQ(ev[5], "s up");
        EXPECT_EQ(ev[6], "shift up");
        EXPECT_EQ(ev[7], "ctrl up");
    });

    runner.run("raii_key_hold_releases_on_scope_exit", [] {
        auto fake = std::make_unique<FakeBackend>(200, 100);
        auto* raw = fake.get();
        AutoGui gui(std::move(fake));
        gui.settings_mut().pause = std::chrono::milliseconds{0};
        {
            auto held = gui.hold({"ctrl"});
            gui.click();
        }
        const auto ev = raw->events();
        EXPECT_EQ(ev.size(), 4U);
        EXPECT_EQ(ev[0], "ctrl down");
        EXPECT_EQ(ev[3], "ctrl up");
    });

    runner.run("failsafe_releases_keys_and_buttons_before_throwing", [] {
        auto fake = std::make_unique<FakeBackend>(100, 50);
        fake->set_pos(Point{0, 0});
        auto* raw = fake.get();
        AutoGui gui(std::move(fake));
        gui.settings_mut().pause = std::chrono::milliseconds{0};

        bool caught_key = false;
        try {
            gui.key_up("ctrl");
        } catch (const Error& e) {
            caught_key = (e.code() == ErrorCode::FailSafe);
        }
        bool caught_btn = false;
        try {
            gui.mouse_up(MouseButton::Left);
        } catch (const Error& e) {
            caught_btn = (e.code() == ErrorCode::FailSafe);
        }
        EXPECT_TRUE(caught_key);
        EXPECT_TRUE(caught_btn);
        const auto ev = raw->events();
        EXPECT_EQ(ev.size(), 2U);
        EXPECT_EQ(ev[0], "ctrl up");
        EXPECT_EQ(ev[1], "button Left up");
    });

    runner.run("stop_latch_blocks_both_mutations_and_screenshots", [] {
        auto fake = std::make_unique<FakeBackend>(200, 100);
        AutoGui gui(std::move(fake));
        gui.settings_mut().pause = std::chrono::milliseconds{0};
        gui.trip_stop();

        bool stopped_click = false;
        try {
            gui.click();
        } catch (const Error& e) {
            stopped_click = (e.code() == ErrorCode::Stopped);
        }
        bool stopped_shot = false;
        try {
            (void)gui.screenshot();
        } catch (const Error& e) {
            stopped_shot = (e.code() == ErrorCode::Stopped);
        }
        EXPECT_TRUE(stopped_click);
        EXPECT_TRUE(stopped_shot);
    });

#ifndef _WIN32
    runner.run("non_windows_window_and_clipboard_return_unsupported", [] {
        bool win_unsupported = false;
        try {
            (void)Window::all_windows();
        } catch (const Error& e) {
            win_unsupported = (e.code() == ErrorCode::UnsupportedPlatform);
        }
        bool clip_unsupported = false;
        try {
            (void)clipboard::get_text();
        } catch (const Error& e) {
            clip_unsupported = (e.code() == ErrorCode::UnsupportedPlatform);
        }
        EXPECT_TRUE(win_unsupported);
        EXPECT_TRUE(clip_unsupported);
    });
#endif

    return runner.exit_code();
}
