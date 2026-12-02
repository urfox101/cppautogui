#include "autogui/stop.hpp"

#include <chrono>

#include "autogui/error.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace autogui::stop {

bool chord_down() noexcept {
#ifdef _WIN32
    const auto down = [](int vk) noexcept {
        return (static_cast<std::uint16_t>(GetAsyncKeyState(vk)) & 0x8000U) != 0U;
    };
    return down(VK_CONTROL) && down(VK_MENU) && down(VK_F12);
#else
    return false;
#endif
}

StopLatch::StopLatch() : state_(std::make_shared<State>()) {}

StopLatch::~StopLatch() noexcept {
    if (poller_.joinable()) {
        poller_.request_stop();
    }
}

void StopLatch::arm() {
    if (state_->started.exchange(true, std::memory_order_seq_cst)) {
        return;
    }
    std::weak_ptr<State> weak = state_;
    poller_ = std::jthread([weak](std::stop_token token) {
        while (!token.stop_requested()) {
            const auto strong = weak.lock();
            if (!strong) {
                return;
            }
            if (chord_down()) {
                strong->tripped.store(true, std::memory_order_seq_cst);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{30});
        }
    });
}

void StopLatch::trip() noexcept { state_->tripped.store(true, std::memory_order_seq_cst); }

bool StopLatch::tripped() const noexcept {
    return state_->tripped.load(std::memory_order_seq_cst);
}

void StopLatch::check() const {
    if (tripped()) {
        throw Error(ErrorCode::Stopped, "stopped by emergency stop chord (Ctrl+Alt+F12)");
    }
}

}  // namespace autogui::stop
