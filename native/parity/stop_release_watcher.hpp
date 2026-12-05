#pragma once
// Releases held input the moment the emergency stop chord trips, without
// waiting for the next tool call. A background thread polls `tripped` every
// `poll` and, on the first true, runs `release` once and exits. Destruction
// requests stop, wakes the wait at once and joins; the owner must not hold
// any lock `release` takes while destroying the watcher.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

namespace cppautogui::native::parity {

class StopReleaseWatcher {
  public:
    using Tripped = std::function<bool()>;
    using Release = std::function<void()>;

    static constexpr std::chrono::milliseconds kDefaultPoll{25};

    StopReleaseWatcher(Tripped tripped, Release release,
                       std::chrono::milliseconds poll = kDefaultPoll)
        : tripped_(std::move(tripped)), release_(std::move(release)), poll_(poll),
          thread_([this](const std::stop_token& token) { watch(token); }) {}

    ~StopReleaseWatcher() = default; // jthread: request_stop, then join
    StopReleaseWatcher(const StopReleaseWatcher&) = delete;
    StopReleaseWatcher& operator=(const StopReleaseWatcher&) = delete;

    // True once `release` has run.
    [[nodiscard]] bool fired() const noexcept { return fired_.load(); }

  private:
    void watch(const std::stop_token& token) {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!token.stop_requested()) {
            bool tripped = false;
            try {
                tripped = tripped_();
            } catch (...) {
                tripped = false;
            }
            if (tripped) {
                lock.unlock();
                try {
                    release_();
                } catch (...) {
                    // The next-call and shutdown paths retry what is still held.
                }
                fired_.store(true);
                return;
            }
            // Wakes early when the owner requests stop.
            (void)wake_.wait_for(lock, token, poll_, [] { return false; });
        }
    }

    Tripped tripped_;
    Release release_;
    std::chrono::milliseconds poll_;
    std::atomic<bool> fired_{false};
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::jthread thread_; // last: started after, and joined before, the rest
};

} // namespace cppautogui::native::parity
