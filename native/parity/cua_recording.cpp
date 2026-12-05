// Trajectory recording: start_recording, stop_recording, recording_status and
// the Session::call hook (cua_record_call) that appends one JSON line per
// tool call to <directory>/trajectory.jsonl and saves returned PNG images.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "cua_recording.hpp"

#include "cua_clipboard.hpp"
#include "cua_tools.hpp"
#include "errors.hpp"
#include "module_state.hpp"

#include <autogui/error.hpp>

#include <array>
#include <cstdio>
#include <ctime>
#include <exception>
#include <filesystem>
#include <memory>
#include <system_error>
#include <utility>

namespace cppautogui::native::parity {
namespace cua_recording {
namespace {

using nlohmann::json;

bool is_continuation(char c) noexcept { return (static_cast<unsigned char>(c) & 0xC0U) == 0x80U; }

std::tm utc_parts(std::chrono::system_clock::time_point time) {
    const std::time_t seconds = std::chrono::system_clock::to_time_t(time);
    std::tm parts{};
    gmtime_s(&parts, &seconds);
    return parts;
}

// Replaces `field` of an arguments object when present.
void redact_field(json& args, std::string_view field) {
    if (!args.is_object()) {
        return;
    }
    const auto it = args.find(field);
    if (it != args.end()) {
        *it = redacted(*it);
    }
}

} // namespace

json redacted(const json& value) {
    if (value.is_string()) {
        return json{{"redacted", true},
                    {"length", cua_clipboard::count_chars(value.get_ref<const std::string&>())}};
    }
    return json{{"redacted", true}};
}

json redact_arguments(std::string_view tool, const json& args) {
    json out = args;
    if (tool == "type_text" || tool == "paste_text" || tool == "clipboard_write") {
        redact_field(out, "text");
    } else if (tool == "ui_set_value") {
        redact_field(out, "value");
    } else if (tool == "run" && out.is_object()) {
        const auto steps = out.find("steps");
        if (steps != out.end() && steps->is_array()) {
            for (auto& step : *steps) {
                if (!step.is_object()) {
                    continue;
                }
                const auto name = step.find("tool");
                const auto step_args = step.find("arguments");
                if (name != step.end() && name->is_string() && step_args != step.end()) {
                    *step_args = redact_arguments(name->get_ref<const std::string&>(), *step_args);
                }
            }
        }
    }
    return out;
}

json trim_large(const json& value) {
    if (value.is_string()) {
        const auto& text = value.get_ref<const std::string&>();
        if (text.size() <= kMaxRecordedStringBytes) {
            return value;
        }
        std::size_t cut = kMaxRecordedStringBytes;
        while (cut > 0 && is_continuation(text[cut])) {
            --cut;
        }
        return text.substr(0, cut) + "...[trimmed " + std::to_string(text.size() - cut) +
               " bytes]";
    }
    if (value.is_array()) {
        json out = json::array();
        const std::size_t keep = std::min(value.size(), kMaxRecordedItems);
        for (std::size_t i = 0; i < keep; ++i) {
            out.push_back(trim_large(value[i]));
        }
        if (value.size() > keep) {
            out.push_back(json{{"trimmed_items", value.size() - keep}});
        }
        return out;
    }
    if (value.is_object()) {
        json out = json::object();
        for (const auto& [key, item] : value.items()) {
            out[key] = trim_large(item);
        }
        return out;
    }
    return value;
}

json redact_result(std::string_view tool, const json& data) {
    json out = data;
    if (tool == "clipboard_read" && out.is_object()) {
        const auto text = out.find("text");
        if (text != out.end() && !text->is_null()) {
            *text = redacted(*text);
        }
    }
    return trim_large(out);
}

std::string iso8601_utc(std::chrono::system_clock::time_point time) {
    const std::tm parts = utc_parts(time);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        time.time_since_epoch()) %
                    1000;
    std::array<char, 40> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday, parts.tm_hour,
                  parts.tm_min, parts.tm_sec, static_cast<int>((ms.count() + 1000) % 1000));
    return buffer.data();
}

std::string folder_stamp(std::chrono::system_clock::time_point time) {
    const std::tm parts = utc_parts(time);
    std::array<char, 24> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "%04d%02d%02dT%02d%02d%02dZ", parts.tm_year + 1900,
                  parts.tm_mon + 1, parts.tm_mday, parts.tm_hour, parts.tm_min, parts.tm_sec);
    return buffer.data();
}

std::optional<std::vector<std::uint8_t>> decode_base64(std::string_view text) {
    const auto digit = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    while (!text.empty() && text.back() == '=') {
        text.remove_suffix(1);
    }
    if (text.size() % 4 == 1) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    out.reserve(text.size() * 3 / 4);
    std::uint32_t buffer = 0;
    int bits = 0;
    for (const char c : text) {
        const int value = digit(c);
        if (value < 0) {
            return std::nullopt;
        }
        buffer = (buffer << 6U) | static_cast<std::uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((buffer >> static_cast<unsigned>(bits)) & 0xFFU));
        }
    }
    return out;
}

json trajectory_line(const Entry& entry) {
    json line{
        {"seq", entry.seq},
        {"tool", entry.tool},
        {"depth", entry.depth},
        {"started", iso8601_utc(entry.started)},
        {"duration_ms", entry.duration.count()},
        {"ok", entry.ok},
    };
    if (entry.error_code || entry.error_message) {
        line["error"] = json{{"code", entry.error_code.value_or("internal")},
                             {"message", entry.error_message.value_or("")}};
    }
    line["arguments"] = redact_arguments(entry.tool, entry.arguments);
    line["result"] = entry.result.is_null() ? json(nullptr) : redact_result(entry.tool, entry.result);
    line["image"] = entry.image ? json(*entry.image) : json(nullptr);
    return line;
}

std::string trajectory_text(const Entry& entry) {
    return trajectory_line(entry).dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
}

} // namespace cua_recording

namespace {

using autogui::Error;
using autogui::ErrorCode;
namespace fs = std::filesystem;
using namespace cua_recording;

struct FileClose {
    void operator()(std::FILE* file) const noexcept { std::fclose(file); }
};
using File = std::unique_ptr<std::FILE, FileClose>;

struct RecordingState {
    bool active{false};
    fs::path directory{};
    bool images{true};
    std::uint64_t steps{0};
    std::uint64_t images_saved{0};
    std::optional<std::string> write_error{};
    File trajectory{};
};

RecordingState& recording_state(Session& session) {
    return session.modules().get<RecordingState>("recording");
}

std::string utf8_path(const fs::path& path) { return cua_clipboard::to_utf8(path.native()); }

fs::path default_root() {
    const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
    if (local == nullptr || *local == L'\0') {
        throw Error(ErrorCode::InvalidArgument,
                    "LOCALAPPDATA is not set; pass an absolute directory");
    }
    return fs::path(local) / L"AutoGui" / L"recordings";
}

File open_file(const fs::path& path, const wchar_t* mode) {
    std::FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), mode) != 0 || file == nullptr) {
        return File{};
    }
    return File{file};
}

// The folder for a new trajectory; never one that already holds one.
fs::path choose_directory(const std::optional<std::string>& requested) {
    if (requested) {
        fs::path path(cua_clipboard::to_utf16(*requested));
        if (!path.is_absolute()) {
            throw Error(ErrorCode::InvalidArgument,
                        "directory must be an absolute path, e.g. C:\\recordings\\run1");
        }
        if (fs::exists(path / L"trajectory.jsonl")) {
            throw Error(ErrorCode::InvalidArgument,
                        "directory already holds a trajectory.jsonl; choose another directory");
        }
        return path;
    }
    const auto root = default_root();
    const auto stamp = cua_clipboard::to_utf16(folder_stamp(std::chrono::system_clock::now()));
    fs::path path = root / stamp;
    for (int suffix = 2; fs::exists(path); ++suffix) {
        path = root / (stamp + L"-" + std::to_wstring(suffix));
    }
    return path;
}

json status_json(const RecordingState& state) {
    return json{
        {"recording", state.active},
        {"directory", state.directory.empty() ? json(nullptr) : json(utf8_path(state.directory))},
        {"steps", state.steps},
        {"images", state.images},
        {"images_saved", state.images_saved},
        {"write_error", state.write_error ? json(*state.write_error) : json(nullptr)},
    };
}

ToolResult start_recording(Session& session, const json& args, const Check& check) {
    const Args a(args, {"directory", "images"}, "struct StartRecording");
    const auto directory = a.opt_string("directory");
    const bool images = a.opt_bool("images").value_or(true);
    if (directory && directory->empty()) {
        throw Error(ErrorCode::InvalidArgument, "directory must not be empty");
    }
    auto& state = recording_state(session);
    if (state.active) {
        throw Error(ErrorCode::InvalidArgument,
                    "already recording; call stop_recording before starting another recording");
    }
    const fs::path path = choose_directory(directory);
    check();
    std::error_code error;
    fs::create_directories(path, error);
    if (error) {
        throw Error(ErrorCode::Io, "could not create the recording directory: " + error.message());
    }
    File file = open_file(path / L"trajectory.jsonl", L"wb");
    if (!file) {
        throw Error(ErrorCode::Io, "could not create trajectory.jsonl in the recording directory");
    }
    state = RecordingState{};
    state.active = true;
    state.directory = path;
    state.images = images;
    state.trajectory = std::move(file);
    auto result = status_json(state);
    result["trajectory"] = utf8_path(path / L"trajectory.jsonl");
    return ToolResult{std::move(result)};
}

ToolResult stop_recording(Session& session, const json& args) {
    const Args a(args, {}, "struct Empty");
    auto& state = recording_state(session);
    state.active = false;
    state.trajectory.reset();
    return ToolResult{status_json(state)};
}

ToolResult recording_status(Session& session, const json& args) {
    const Args a(args, {}, "struct Empty");
    return ToolResult{status_json(recording_state(session))};
}

bool is_recording_tool(std::string_view name) noexcept {
    return name == "start_recording" || name == "stop_recording" || name == "recording_status";
}

// Appends one entry; failures are kept for recording_status, never thrown:
// the recorded call has already taken effect.
void append(RecordingState& state, Entry entry, const std::optional<std::string>& png) noexcept {
    try {
        entry.seq = ++state.steps;
        if (png && state.images) {
            const auto bytes = decode_base64(*png);
            const auto name = std::to_string(entry.seq) + ".png";
            const File image = bytes ? open_file(state.directory / cua_clipboard::to_utf16(name), L"wb")
                                     : File{};
            if (image && std::fwrite(bytes->data(), 1, bytes->size(), image.get()) == bytes->size()) {
                entry.image = name;
                ++state.images_saved;
            } else {
                state.write_error = "could not save image " + name;
            }
        }
        const std::string line = trajectory_text(entry);
        if (!state.trajectory ||
            std::fwrite(line.data(), 1, line.size(), state.trajectory.get()) != line.size() ||
            std::fflush(state.trajectory.get()) != 0) {
            state.write_error = "could not append to trajectory.jsonl";
        }
    } catch (...) {
        state.write_error = "could not record a step";
    }
}

} // namespace

ToolResult call_cua_recording(Session& session, const std::string& name, const json& args,
                              const Check& check_in) {
    const Check check = check_in ? check_in : Check([] {});
    if (name == "start_recording") {
        return start_recording(session, args, check);
    }
    if (name == "stop_recording") {
        return stop_recording(session, args);
    }
    if (name == "recording_status") {
        return recording_status(session, args);
    }
    throw Error(ErrorCode::InvalidArgument, "unknown tool");
}

ToolResult cua_record_call(Session& session, const std::string& name, const json& arguments,
                           const std::function<ToolResult()>& dispatch) {
    if (is_recording_tool(name) || !session.modules().has("recording") ||
        !recording_state(session).active) {
        return dispatch();
    }
    Entry entry;
    entry.tool = name;
    entry.depth = session.depth();
    entry.started = std::chrono::system_clock::now();
    entry.arguments = arguments;
    const auto begin = std::chrono::steady_clock::now();
    const auto elapsed = [&begin] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begin);
    };
    ToolResult result;
    try {
        result = dispatch();
    } catch (...) {
        entry.duration = elapsed();
        entry.ok = false;
        try {
            const ToolError error = report(std::current_exception());
            entry.error_code = error.code;
            entry.error_message = error.message;
        } catch (...) {
            entry.error_code = "internal";
        }
        // The session may have stopped recording during the call.
        if (auto& state = recording_state(session); state.active) {
            append(state, std::move(entry), std::nullopt);
        }
        throw;
    }
    entry.duration = elapsed();
    entry.ok = !result.is_error;
    if (result.is_error) {
        const auto code = result.data.find("code");
        entry.error_code = code != result.data.end() && code->is_string()
                               ? code->get<std::string>()
                               : std::string("internal");
        const auto message = result.data.find("message");
        entry.error_message = message != result.data.end() && message->is_string()
                                  ? message->get<std::string>()
                                  : std::string();
    }
    entry.result = result.data;
    if (auto& state = recording_state(session); state.active) {
        append(state, std::move(entry), result.png_base64);
    }
    return result;
}

} // namespace cppautogui::native::parity
