#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <istream>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>

namespace autogui::mcp {

constexpr std::size_t kMaxMessageBytes = 1024U * 1024U;
constexpr std::string_view kProtocolVersion = "2025-11-25";

/// Lock-free per-request cancellation token (avoids mutex contention during hot polling).
class CancelToken {
public:
    CancelToken() : flag_(std::make_shared<std::atomic<bool>>(false)) {}
    explicit CancelToken(std::shared_ptr<std::atomic<bool>> flag) : flag_(std::move(flag)) {}

    void cancel() const noexcept { flag_->store(true, std::memory_order_release); }
    [[nodiscard]] bool is_cancelled() const noexcept {
        return flag_->load(std::memory_order_acquire);
    }

private:
    std::shared_ptr<std::atomic<bool>> flag_;
};

using ToolHandler =
    std::function<std::string(std::string_view tool_name, std::string_view arguments_json,
                              const CancelToken& cancel)>;

class Server {
public:
    explicit Server(ToolHandler handler);

    /// Handles a single newline-delimited JSON-RPC 2.0 request line.
    /// Returns std::nullopt for notifications.
    [[nodiscard]] std::optional<std::string> handle_line(std::string_view raw_line,
                                                         const CancelToken& cancel = {});

    /// Runs the bounded stdio JSON-RPC loop until EOF.
    void run_stdio(std::istream& in, std::ostream& out);

    [[nodiscard]] bool is_initialized() const noexcept { return initialized_; }
    [[nodiscard]] bool is_ready() const noexcept { return ready_; }

    /// Extracts a top-level string or raw JSON field from a flat JSON object (minimal helper).
    [[nodiscard]] static std::optional<std::string> extract_json_string(std::string_view json,
                                                                        std::string_view key);
    [[nodiscard]] static std::optional<std::string> extract_json_id(std::string_view json);
    [[nodiscard]] static std::string json_escape(std::string_view text);

private:
    ToolHandler handler_;
    bool initialized_{false};
    bool ready_{false};
    std::mutex pending_mutex_;
    std::unordered_map<std::string, CancelToken> pending_;
};

}  // namespace autogui::mcp
