#include "autogui/action_log.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "autogui/mcp_server.hpp"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace autogui {
namespace {

constexpr std::string_view kLogPrefix = "actions-";
constexpr std::string_view kLogSuffix = ".jsonl";
constexpr std::size_t kYmdLength = 10;
constexpr std::size_t kExpectedLogNameLength = kLogPrefix.size() + kYmdLength + kLogSuffix.size();

bool is_ascii_digit(char c) noexcept { return c >= '0' && c <= '9'; }

std::optional<int> parse_fixed_uint(std::string_view sv) noexcept {
    if (sv.empty()) {
        return std::nullopt;
    }
    int value = 0;
    for (const char c : sv) {
        if (!is_ascii_digit(c)) {
            return std::nullopt;
        }
        value = value * 10 + (c - '0');
    }
    return value;
}

std::optional<std::chrono::sys_days> parse_ymd(std::string_view ymd) noexcept {
    if (ymd.size() != kYmdLength || ymd[4] != '-' || ymd[7] != '-') {
        return std::nullopt;
    }
    const auto year_opt = parse_fixed_uint(ymd.substr(0, 4));
    const auto month_opt = parse_fixed_uint(ymd.substr(5, 2));
    const auto day_opt = parse_fixed_uint(ymd.substr(8, 2));
    if (!year_opt || !month_opt || !day_opt) {
        return std::nullopt;
    }
    const std::chrono::year_month_day parsed{
        std::chrono::year{*year_opt},
        std::chrono::month{static_cast<unsigned>(*month_opt)},
        std::chrono::day{static_cast<unsigned>(*day_opt)},
    };
    if (!parsed.ok()) {
        return std::nullopt;
    }
    return std::chrono::sys_days{parsed};
}

std::size_t count_utf8_chars(std::string_view text) noexcept {
    std::size_t count = 0;
    for (const unsigned char c : text) {
        if ((c & 0xC0u) != 0x80u) {
            ++count;
        }
    }
    return count;
}

std::string_view truncate_utf8_prefix(std::string_view text, std::size_t max_bytes) noexcept {
    if (text.size() <= max_bytes) {
        return text;
    }
    std::size_t end = max_bytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u) {
        --end;
    }
    return text.substr(0, end);
}

bool is_sensitive_text_tool(std::string_view tool_name) noexcept {
    return tool_name == "type_text" || tool_name == "paste" || tool_name == "ui_set_value";
}

std::string flatten_single_line(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char c : input) {
        out.push_back((c == '\n' || c == '\r') ? ' ' : c);
    }
    return out;
}

bool is_balanced_json_object(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        ++i;
    }
    if (i >= s.size() || s[i] != '{') {
        return false;
    }
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (in_str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                in_str = false;
            }
        } else {
            if (c == '"') {
                in_str = true;
            } else if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                --depth;
                if (depth == 0) {
                    ++i;
                    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
                        ++i;
                    }
                    return i == s.size() && c == '}';
                }
                if (depth < 0) {
                    return false;
                }
            }
        }
    }
    return false;
}

std::tm to_utc_tm(std::chrono::system_clock::time_point tp) noexcept {
    const std::time_t raw = std::chrono::system_clock::to_time_t(tp);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &raw);
#else
    gmtime_r(&raw, &utc);
#endif
    return utc;
}

} // namespace

std::string redact_tool_args(std::string_view tool_name, std::string_view args_json,
                             std::size_t max_len) {
    if (is_sensitive_text_tool(tool_name)) {
        std::size_t char_count = 0;
        if (const auto text = mcp::Server::extract_json_string(args_json, "text")) {
            char_count = count_utf8_chars(*text);
        } else if (const auto value = mcp::Server::extract_json_string(args_json, "value")) {
            char_count = count_utf8_chars(*value);
        }
        return "{\"text_chars\":" + std::to_string(char_count) + "}";
    }
    if (tool_name == "run") {
        return "{\"redacted\":true,\"batch_bytes\":" + std::to_string(args_json.size()) + "}";
    }
    if (args_json.empty()) {
        return "{}";
    }
    const std::string single_line = flatten_single_line(args_json);
    if (!is_balanced_json_object(single_line)) {
        return "{\"_raw_invalid_json\":\"" +
               mcp::Server::json_escape(truncate_utf8_prefix(single_line, max_len)) + "\"}";
    }
    if (single_line.size() <= max_len) {
        return single_line;
    }
    const std::size_t preview_budget = max_len > 64 ? (max_len - 64) : max_len;
    const std::string_view prefix = truncate_utf8_prefix(single_line, preview_budget);
    return "{\"truncated\":true,\"original_bytes\":" + std::to_string(args_json.size()) +
           ",\"preview\":\"" + mcp::Server::json_escape(prefix) + "...\"}";
}

std::vector<std::string> find_expired_logs(const std::vector<std::string>& names,
                                           std::string_view today_ymd, int retention_days) {
    std::vector<std::string> expired;
    if (retention_days < 0) {
        return expired;
    }
    const auto today_days = parse_ymd(today_ymd);
    if (!today_days) {
        return expired;
    }
    for (const auto& name : names) {
        if (name.size() != kExpectedLogNameLength) {
            continue;
        }
        const std::string_view sv{name};
        if (!sv.starts_with(kLogPrefix) || !sv.ends_with(kLogSuffix)) {
            continue;
        }
        const auto file_days = parse_ymd(sv.substr(kLogPrefix.size(), kYmdLength));
        if (!file_days) {
            continue;
        }
        if ((*today_days - *file_days).count() > retention_days) {
            expired.push_back(name);
        }
    }
    return expired;
}

std::size_t prune_old_logs(const std::filesystem::path& dir, std::string_view today_ymd,
                           int retention_days) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return 0;
    }
    std::vector<std::string> candidate_names;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) {
            break;
        }
        std::error_code status_ec;
        if (entry.is_regular_file(status_ec) && !status_ec) {
            candidate_names.push_back(entry.path().filename().string());
        }
    }
    const auto expired = find_expired_logs(candidate_names, today_ymd, retention_days);
    std::size_t removed_count = 0;
    for (const auto& name : expired) {
        std::error_code remove_ec;
        if (std::filesystem::remove(dir / name, remove_ec) && !remove_ec) {
            ++removed_count;
        }
    }
    return removed_count;
}

std::string format_utc_timestamp(std::chrono::system_clock::time_point tp) {
    const std::tm utc = to_utc_tm(tp);
    char buf[32];
    const int n =
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ", utc.tm_year + 1900,
                      utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

std::string format_utc_ymd(std::chrono::system_clock::time_point tp) {
    const std::tm utc = to_utc_tm(tp);
    char buf[16];
    const int n = std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", utc.tm_year + 1900,
                                utc.tm_mon + 1, utc.tm_mday);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

std::int64_t current_process_id() noexcept {
#ifdef _WIN32
    return static_cast<std::int64_t>(_getpid());
#else
    return static_cast<std::int64_t>(::getpid());
#endif
}

ActionLogger::ActionLogger(std::filesystem::path log_dir, int retention_days,
                           SystemClockFn clock_fn)
    : log_dir_(std::move(log_dir)), retention_days_(retention_days),
      clock_fn_(std::move(clock_fn)) {
    if (!clock_fn_) {
        clock_fn_ = []() { return std::chrono::system_clock::now(); };
    }
}

std::string ActionLogger::format_entry(std::string_view ts_iso8601, std::int64_t pid,
                                       std::string_view tool_name, std::string_view args_json,
                                       bool ok, std::int64_t duration_ms,
                                       std::string_view error_code,
                                       std::string_view error_message) {
    const std::string redacted_args = redact_tool_args(tool_name, args_json);
    std::string line;
    line.reserve(128 + redacted_args.size());
    line += "{\"ts\":\"";
    line += mcp::Server::json_escape(ts_iso8601);
    line += "\",\"pid\":";
    line += std::to_string(pid);
    line += ",\"tool\":\"";
    line += mcp::Server::json_escape(tool_name);
    line += "\",\"args\":";
    line += redacted_args;
    line += ",\"ok\":";
    line += (ok ? "true" : "false");
    line += ",\"duration_ms\":";
    line += std::to_string(duration_ms);
    if (!error_code.empty()) {
        line += ",\"error_code\":\"";
        line += mcp::Server::json_escape(error_code);
        line += "\"";
    }
    if (!error_message.empty()) {
        line += ",\"error\":\"";
        line += mcp::Server::json_escape(error_message);
        line += "\"";
    }
    line += "}";
    return line;
}

void ActionLogger::record(std::string_view tool_name, std::string_view args_json, bool ok,
                          std::int64_t duration_ms, std::string_view error_code,
                          std::string_view error_message) {
    const auto now = clock_fn_();
    const std::string ts = format_utc_timestamp(now);
    const std::string ymd = format_utc_ymd(now);
    const std::string line = format_entry(ts, current_process_id(), tool_name, args_json, ok,
                                          duration_ms, error_code, error_message);

    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code ec;
    std::filesystem::create_directories(log_dir_, ec);
    if (ec) {
        return;
    }
    if (last_pruned_ymd_ != ymd) {
        prune_old_logs(log_dir_, ymd, retention_days_);
        last_pruned_ymd_ = ymd;
    }
    const auto file_path = log_dir_ / (std::string(kLogPrefix) + ymd + std::string(kLogSuffix));
    std::ofstream ofs(file_path, std::ios::out | std::ios::app);
    if (!ofs.is_open()) {
        return;
    }
    ofs << line << '\n';
    ofs.flush();
}

} // namespace autogui
