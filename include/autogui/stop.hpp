#pragma once

#include <atomic>
#include <memory>
#include <thread>

namespace autogui::stop {

[[nodiscard]] bool chord_down() noexcept;

class StopLatch {
  public:
    StopLatch();
    ~StopLatch() noexcept;

    StopLatch(const StopLatch&) = delete;
    StopLatch& operator=(const StopLatch&) = delete;
    StopLatch(StopLatch&&) noexcept = default;
    StopLatch& operator=(StopLatch&&) noexcept = default;

    void arm();
    void trip() noexcept;
    [[nodiscard]] bool tripped() const noexcept;
    void check() const;

  private:
    struct State {
        std::atomic<bool> tripped{false};
        std::atomic<bool> started{false};
    };

    std::shared_ptr<State> state_;
    std::jthread poller_;
};

} // namespace autogui::stop
