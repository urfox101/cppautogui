#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "autogui/action_log.hpp"
#include "autogui/diff.hpp"
#include "autogui/error.hpp"
#include "autogui/gui.hpp"
#include "autogui/mcp_server.hpp"
#include "autogui/stop.hpp"
#include "autogui/types.hpp"
#include "autogui/window.hpp"

namespace autogui {

inline constexpr std::chrono::seconds kDefaultCaptureProofTtl{60};
inline constexpr std::size_t kMaxRunSteps = 8;
inline constexpr std::size_t kMaxRunNestingDepth = 4;

struct CaptureProof {
    std::string capture_id;
    std::chrono::steady_clock::time_point created_at{};
    std::chrono::seconds ttl{kDefaultCaptureProofTtl};
    Size image_size{0, 0};
    Rect target_region{0, 0, 0, 0};
    bool consumed{false};

    [[nodiscard]] bool is_expired(std::chrono::steady_clock::time_point now) const noexcept {
        return (now - created_at) > ttl;
    }

    [[nodiscard]] bool is_valid(std::chrono::steady_clock::time_point now) const noexcept {
        return !consumed && !capture_id.empty() && !is_expired(now);
    }
};

class OverlayNotice {
  public:
    OverlayNotice() = default;
    explicit OverlayNotice(std::string_view initial_message);

    OverlayNotice(const OverlayNotice&) = delete;
    OverlayNotice& operator=(const OverlayNotice&) = delete;
    OverlayNotice(OverlayNotice&& other) noexcept;
    OverlayNotice& operator=(OverlayNotice&& other) noexcept;
    ~OverlayNotice() noexcept;

    void show(std::string_view message);
    void hide() noexcept;

    [[nodiscard]] bool is_active() const noexcept { return active_; }
    [[nodiscard]] const std::string& message() const noexcept { return message_; }

  private:
    bool active_{false};
    std::string message_;
#ifdef _WIN32
    void* hwnd_{nullptr};
#endif
};

class ScreensaverLease {
  public:
    using HookFn = std::function<void()>;

    ScreensaverLease() = default;
    ScreensaverLease(HookFn on_pause, HookFn on_resume);

    ScreensaverLease(const ScreensaverLease&) = delete;
    ScreensaverLease& operator=(const ScreensaverLease&) = delete;
    ScreensaverLease(ScreensaverLease&& other) noexcept;
    ScreensaverLease& operator=(ScreensaverLease&& other) noexcept;
    ~ScreensaverLease() noexcept;

    void pause();
    void resume() noexcept;

    [[nodiscard]] bool is_paused() const noexcept { return paused_; }
    [[nodiscard]] std::uint64_t pause_count() const noexcept { return pause_count_; }
    [[nodiscard]] std::string status_json() const;

  private:
    bool paused_{false};
    std::uint64_t pause_count_{0};
    HookFn on_pause_;
    HookFn on_resume_;
};

class McpSession {
  public:
    using SteadyClockFn = std::function<std::chrono::steady_clock::time_point()>;

    class DepthGuard {
      public:
        explicit DepthGuard(std::size_t& depth, std::size_t max_depth = kMaxRunNestingDepth);

        DepthGuard(const DepthGuard&) = delete;
        DepthGuard& operator=(const DepthGuard&) = delete;
        DepthGuard(DepthGuard&&) = delete;
        DepthGuard& operator=(DepthGuard&&) = delete;
        ~DepthGuard() noexcept;

      private:
        std::size_t* depth_{nullptr};
    };

    McpSession(AutoGui& gui, stop::StopLatch& stop_latch, ActionLogger* logger = nullptr,
               SteadyClockFn clock_fn = {});

    McpSession(const McpSession&) = delete;
    McpSession& operator=(const McpSession&) = delete;
    McpSession(McpSession&&) = delete;
    McpSession& operator=(McpSession&&) = delete;
    ~McpSession() = default;

    [[nodiscard]] std::string call_tool(std::string_view tool_name,
                                        std::string_view args_json = "{}",
                                        const mcp::CancelToken* cancel_token = nullptr);

    [[nodiscard]] static bool is_forbidden_stop_hotkey(const std::vector<std::string>& keys);
    [[nodiscard]] static bool is_mutating_tool(std::string_view tool_name,
                                               std::string_view args_json = "{}");

    void invalidate_capture_proof() noexcept;

    [[nodiscard]] std::size_t run_depth() const noexcept { return depth_; }
    [[nodiscard]] const std::optional<CaptureProof>& active_capture_proof() const noexcept {
        return active_proof_;
    }
    [[nodiscard]] OverlayNotice& overlay_notice() noexcept { return overlay_; }
    [[nodiscard]] const OverlayNotice& overlay_notice() const noexcept { return overlay_; }
    [[nodiscard]] ScreensaverLease& screensaver_lease() noexcept { return screensaver_; }
    [[nodiscard]] const ScreensaverLease& screensaver_lease() const noexcept {
        return screensaver_;
    }

  private:
    std::string dispatch_tool(std::string_view tool_name, std::string_view args_json,
                              const mcp::CancelToken* cancel_token);

    void ensure_not_cancelled(const mcp::CancelToken* cancel_token) const;
    void ensure_not_stopped_for_mutation(std::string_view tool_name,
                                         std::string_view args_json) const;
    CaptureProof consume_capture_proof(std::string_view args_json);

    std::string handle_session_status();
    std::string handle_cursor_position();
    std::string handle_screen_size();
    std::string handle_capture(std::string_view args_json);
    std::string handle_click_at(std::string_view args_json);
    std::string handle_pointer_move(std::string_view args_json);
    std::string handle_drag(std::string_view args_json);
    std::string handle_scroll(std::string_view args_json);
    std::string handle_type_text(std::string_view args_json);
    std::string handle_hotkey(std::string_view args_json);
    std::string handle_wait_change(std::string_view args_json,
                                   const mcp::CancelToken* cancel_token);
    std::string handle_screensaver(std::string_view args_json);
    std::string handle_run(std::string_view args_json, const mcp::CancelToken* cancel_token);

    AutoGui& gui_;
    stop::StopLatch& stop_latch_;
    ActionLogger* logger_{nullptr};
    SteadyClockFn clock_fn_;

    std::size_t depth_{0};
    std::uint64_t next_capture_seq_{1};
    std::optional<CaptureProof> active_proof_;
    OverlayNotice overlay_;
    ScreensaverLease screensaver_;
};

} // namespace autogui
