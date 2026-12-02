#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace autogui {

inline constexpr int kDefaultLogRetentionDays = 30;
inline constexpr std::size_t kDefaultMaxArgLogLength = 512;

[[nodiscard]] std::string redact_tool_args(std::string_view tool_name, std::string_view args_json,
                                           std::size_t max_len = kDefaultMaxArgLogLength);

[[nodiscard]] std::vector<std::string>
find_expired_logs(const std::vector<std::string>& names, std::string_view today_ymd,
                  int retention_days = kDefaultLogRetentionDays);

std::size_t prune_old_logs(const std::filesystem::path& dir, std::string_view today_ymd,
                           int retention_days = kDefaultLogRetentionDays);

[[nodiscard]] std::string format_utc_timestamp(std::chrono::system_clock::time_point tp);
[[nodiscard]] std::string format_utc_ymd(std::chrono::system_clock::time_point tp);
[[nodiscard]] std::int64_t current_process_id() noexcept;

class ActionLogger {
  public:
    using SystemClockFn = std::function<std::chrono::system_clock::time_point()>;

    explicit ActionLogger(std::filesystem::path log_dir,
                          int retention_days = kDefaultLogRetentionDays,
                          SystemClockFn clock_fn = {});

    ActionLogger(const ActionLogger&) = delete;
    ActionLogger& operator=(const ActionLogger&) = delete;
    ActionLogger(ActionLogger&&) = delete;
    ActionLogger& operator=(ActionLogger&&) = delete;
    ~ActionLogger() = default;

    void record(std::string_view tool_name, std::string_view args_json, bool ok,
                std::int64_t duration_ms = 0, std::string_view error_code = {},
                std::string_view error_message = {});

    [[nodiscard]] static std::string
    format_entry(std::string_view ts_iso8601, std::int64_t pid, std::string_view tool_name,
                 std::string_view args_json, bool ok, std::int64_t duration_ms = 0,
                 std::string_view error_code = {}, std::string_view error_message = {});

    [[nodiscard]] const std::filesystem::path& log_dir() const noexcept { return log_dir_; }
    [[nodiscard]] int retention_days() const noexcept { return retention_days_; }

  private:
    std::filesystem::path log_dir_;
    int retention_days_{kDefaultLogRetentionDays};
    SystemClockFn clock_fn_;
    mutable std::mutex mutex_;
    std::string last_pruned_ymd_;
};

} // namespace autogui
