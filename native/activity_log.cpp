#include "activity_log.hpp"

#include "catalog.hpp"
#include "parity/argument_redaction.hpp"

#include <autogui/action_log.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <optional>

namespace cppautogui::native {
namespace {

using nlohmann::json;
std::filesystem::path config_directory() {
    if (const auto* local = _wgetenv(L"LOCALAPPDATA"); local && *local) {
        return std::filesystem::path(local) / L"AutoGui";
    }
    return {};
}

std::optional<bool> env_switch(const char* name) {
    const auto* raw = std::getenv(name);
    if (!raw) {
        return std::nullopt;
    }
    std::string_view value(raw);
    const auto first = value.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string_view::npos) {
        return std::nullopt;
    }
    std::string normalized(value.substr(first, value.find_last_not_of(" \t\r\n\f\v") - first + 1));
    for (auto& ch : normalized) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    if (normalized == "1" || normalized == "on" || normalized == "true" || normalized == "yes") {
        return true;
    }
    if (normalized == "0" || normalized == "off" || normalized == "false" || normalized == "no") {
        return false;
    }
    return std::nullopt;
}

ActivitySettings file_settings() {
    const auto directory = config_directory();
    if (directory.empty()) {
        return {};
    }
    std::ifstream input(directory / L"settings.json", std::ios::binary);
    if (!input) {
        return {};
    }
    // Bound the work and memory spent reading settings on every tool call.
    std::array<char, 4097> bytes{};
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!input.eof() || input.bad()) {
        return {};
    }
    const auto config = json::parse(bytes.data(), bytes.data() + input.gcount(), nullptr, false);
    if (!config.is_object()) {
        return {};
    }
    const auto read = [&](const char* field) -> std::optional<bool> {
        const auto setting = config.find(field);
        if (setting == config.end()) {
            return true;
        }
        return setting->is_boolean() ? std::optional(setting->get<bool>()) : std::nullopt;
    };
    const auto overlay = read("overlay");
    const auto action_log = read("action_log");
    if (!overlay || !action_log) {
        return {};
    }
    return {*overlay, *action_log};
}

void append_line(const std::filesystem::path& path, const std::string& line) {
    // Write one complete record with append-only access. Several MCP servers
    // can share the file without seeking to each other's end-of-file offsets.
    const HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        CloseHandle(file);
    }
}

} // namespace

ActivitySettings activity_settings() {
    const auto overlay = env_switch("AUTOGUI_OVERLAY");
    const auto action_log = env_switch("AUTOGUI_ACTION_LOG");
    const auto settings = overlay && action_log ? ActivitySettings{} : file_settings();
    return {overlay.value_or(settings.overlay), action_log.value_or(settings.action_log)};
}

std::filesystem::path action_log_directory() {
    const auto directory = config_directory();
    return (directory.empty() ? std::filesystem::path(L"cppautogui") : directory) / L"logs";
}

void ActivityLog::record(std::string_view tool, const json& arguments, bool ok,
                         std::chrono::milliseconds elapsed, std::string_view error_code,
                         bool in_run) noexcept {
    try {
        const auto& catalog = served_catalog();
        const auto& legacy = tool_catalog();
        const auto has_tool = [tool](const json& definitions) {
            return std::any_of(definitions.begin(), definitions.end(), [tool](const json& item) {
                return item.at("name") == tool;
            });
        };
        auto logged = parity::redact_tool_arguments(tool, arguments, catalog, &legacy);
        const std::string_view name = has_tool(catalog) || has_tool(legacy) ? tool : "<unknown>";
        const auto now = std::chrono::system_clock::now();
        const auto day = autogui::format_utc_ymd(now);
        std::error_code ignored;
        std::filesystem::create_directories(directory_, ignored);
        if (day != last_pruned_day_) {
            autogui::prune_old_logs(directory_, day);
            last_pruned_day_ = day;
        }
        json entry = {
            {"ts", autogui::format_utc_timestamp(now)}, {"pid", autogui::current_process_id()},
            {"tool", name}, {"args", std::move(logged)}, {"ok", ok},
            {"duration_ms", elapsed.count()},
        };
        if (!error_code.empty()) {
            entry["error_code"] = error_code;
        }
        if (in_run) {
            entry["in_run"] = true;
        }
        append_line(directory_ / ("actions-" + day + ".jsonl"), entry.dump() + '\n');
    } catch (...) {
        // Local logging can fail on a full or read-only disk. Never turn a
        // completed input action into an error that could be retried.
    }
}

} // namespace cppautogui::native
