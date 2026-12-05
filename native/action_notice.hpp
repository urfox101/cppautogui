#pragma once

#include <cstdint>
#include <memory>

namespace autogui::stop { class StopLatch; }

namespace cppautogui::native {

// Owned by the MCP session. Call begin() and destroy its activity on the
// session thread. The stop latch must outlive the notice and its UI thread.
class ActionNotice {
    class Worker;

  public:
    class Activity {
      public:
        ~Activity();
        Activity(const Activity&) = delete;
        Activity& operator=(const Activity&) = delete;

      private:
        friend class ActionNotice;
        explicit Activity(Worker* worker) noexcept : worker_(worker) {}
        Worker* worker_;
    };

    explicit ActionNotice(const autogui::stop::StopLatch& stop) noexcept;
    ~ActionNotice();
    ActionNotice(const ActionNotice&) = delete;
    ActionNotice& operator=(const ActionNotice&) = delete;

    // Enabled activity keeps the notice visible until 15 seconds after it ends.
    // Disabling the notice or tripping the shared stop latch hides it early.
    [[nodiscard]] Activity begin(bool enabled) noexcept;

  private:
    const autogui::stop::StopLatch& stop_;
    std::unique_ptr<Worker> worker_;
    bool attempted_{};
};

[[nodiscard]] bool is_action_notice_window(std::uintptr_t window) noexcept;

} // namespace cppautogui::native
