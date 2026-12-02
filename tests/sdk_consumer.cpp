#include <autogui/autogui.hpp>

#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

int main() {
    auto backend = std::make_unique<autogui::FakeBackend>(640, 480);
    auto* fake = backend.get();
    fake->set_pos({20, 30});
    auto settings = autogui::Settings::for_screen(640, 480);
    settings.pause = std::chrono::milliseconds{0};
    settings.stop_key = false;

    autogui::AutoGui gui(std::move(backend), std::move(settings));
    gui.move_to(100, 150);
    gui.write(std::string(100, 'x'));
    if (gui.position() != autogui::Point{100, 150} || fake->events().size() != 2) {
        std::cerr << "Unexpected FakeBackend position or event count\n";
        return 1;
    }
    if (autogui::tweens::ease_in_quad(0.5) != 0.25) {
        std::cerr << "Unexpected ease_in_quad result\n";
        return 1;
    }
    std::cout << "C++20 SDK consumer passed\n";
}
