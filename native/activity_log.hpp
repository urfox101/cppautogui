#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace cppautogui::native {

struct ActivitySettings {
    bool overlay{true};
    bool action_log{true};
};

// Reads the user's rsautogui settings and applies per-process overrides.
[[nodiscard]] ActivitySettings activity_settings();
[[nodiscard]] std::filesystem::path action_log_directory();

class ActivityLog {
public:
    void record(std::string_view tool, const nlohmann::json& arguments, bool ok,
                std::chrono::milliseconds elapsed, std::string_view error_code,
                bool in_run) noexcept;

private:
    std::filesystem::path directory_{action_log_directory()};
    std::string last_pruned_day_;
};

} // namespace cppautogui::native
