#include <iostream>

#include "autogui/autogui.hpp"
#include "autogui/locate.hpp"

int main() {
    auto fake = std::make_unique<autogui::FakeBackend>(1280, 720);
    autogui::AutoGui gui(std::move(fake));
    gui.settings_mut().pause = std::chrono::milliseconds{0};

    gui.move_to(320, 240);
    gui.click();
    gui.write("hello from cppautogui");
    gui.hotkey({"ctrl", "a"});

    const auto shot = gui.screenshot();
    std::cout << "Captured " << shot.width() << "x" << shot.height() << " frame\n";
    return 0;
}
