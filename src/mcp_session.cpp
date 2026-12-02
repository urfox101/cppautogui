#include "autogui/mcp_session.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "autogui/keys.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace autogui {
namespace {

std::size_t skip_ws(std::string_view s, std::size_t i) noexcept {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
        ++i;
    }
    return i;
}

/// Depth-1 lexical JSON object scanner: ignores keys appearing inside string values or nested
/// objects.
std::optional<std::size_t> find_json_value_start(std::string_view json, std::string_view key) {
    std::size_t i = skip_ws(json, 0);
    if (i >= json.size() || json[i] != '{') {
        return std::nullopt;
    }
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    while (i < json.size()) {
        const char c = json[i];
        if (in_str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                in_str = false;
            }
            ++i;
            continue;
        }
        if (c == '{' || c == '[') {
            ++depth;
            ++i;
            continue;
        }
        if (c == '}' || c == ']') {
            --depth;
            ++i;
            continue;
        }
        if (c == '"' && depth == 1) {
            const std::size_t key_start = i + 1;
            ++i;
            bool k_esc = false;
            while (i < json.size()) {
                const char kc = json[i];
                if (k_esc) {
                    k_esc = false;
                } else if (kc == '\\') {
                    k_esc = true;
                } else if (kc == '"') {
                    break;
                }
                ++i;
            }
            if (i >= json.size()) {
                return std::nullopt;
            }
            const std::string_view found_key = json.substr(key_start, i - key_start);
            ++i; // consume closing quote
            const std::size_t after_ws = skip_ws(json, i);
            if (after_ws < json.size() && json[after_ws] == ':') {
                const std::size_t val_start = skip_ws(json, after_ws + 1);
                if (found_key == key) {
                    return val_start;
                }
                i = after_ws + 1;
                continue;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
        }
        ++i;
    }
    return std::nullopt;
}

void validate_point_in_bounds(int x, int y, Size image_size, const char* op) {
    if (x < 0 || y < 0 || x >= image_size.width || y >= image_size.height) {
        throw Error(ErrorCode::InvalidArgument,
                    std::string{op} + " coordinates out of captured image bounds");
    }
}

std::optional<int> extract_json_int(std::string_view json, std::string_view key) {
    const auto start = find_json_value_start(json, key);
    if (!start || *start >= json.size()) {
        return std::nullopt;
    }
    int value = 0;
    const char* begin = json.data() + *start;
    const char* end = json.data() + json.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr == begin) {
        return std::nullopt;
    }
    return value;
}

std::vector<std::string> extract_json_string_array(std::string_view json, std::string_view key) {
    std::vector<std::string> out;
    const auto start = find_json_value_start(json, key);
    if (!start || *start >= json.size() || json[*start] != '[') {
        return out;
    }
    std::size_t i = *start + 1;
    while (i < json.size()) {
        i = skip_ws(json, i);
        if (i >= json.size() || json[i] == ']') {
            break;
        }
        if (json[i] == ',') {
            ++i;
            continue;
        }
        if (json[i] == '"') {
            ++i;
            std::string item;
            bool esc = false;
            while (i < json.size()) {
                const char c = json[i++];
                if (esc) {
                    item.push_back(c);
                    esc = false;
                } else if (c == '\\') {
                    esc = true;
                } else if (c == '"') {
                    break;
                } else {
                    item.push_back(c);
                }
            }
            out.push_back(std::move(item));
        } else {
            ++i;
        }
    }
    return out;
}

std::vector<std::string> extract_json_object_array(std::string_view json, std::string_view key) {
    std::vector<std::string> out;
    const auto start = find_json_value_start(json, key);
    if (!start || *start >= json.size() || json[*start] != '[') {
        return out;
    }
    std::size_t i = *start + 1;
    while (i < json.size()) {
        i = skip_ws(json, i);
        if (i >= json.size() || json[i] == ']') {
            break;
        }
        if (json[i] == '{') {
            const std::size_t obj_start = i;
            int depth = 0;
            bool in_str = false;
            bool esc = false;
            while (i < json.size()) {
                const char c = json[i++];
                if (in_str) {
                    if (esc) {
                        esc = false;
                    } else if (c == '\\') {
                        esc = true;
                    } else if (c == '"') {
                        in_str = false;
                    }
                } else if (c == '"') {
                    in_str = true;
                } else if (c == '{') {
                    ++depth;
                } else if (c == '}') {
                    --depth;
                    if (depth == 0) {
                        out.emplace_back(json.substr(obj_start, i - obj_start));
                        break;
                    }
                }
            }
        } else {
            ++i;
        }
    }
    return out;
}

} // namespace

OverlayNotice::OverlayNotice(std::string_view initial_message) { show(initial_message); }

OverlayNotice::OverlayNotice(OverlayNotice&& other) noexcept
    : active_(std::exchange(other.active_, false)), message_(std::move(other.message_))
#ifdef _WIN32
      ,
      hwnd_(std::exchange(other.hwnd_, nullptr))
#endif
{
}

OverlayNotice& OverlayNotice::operator=(OverlayNotice&& other) noexcept {
    if (this != &other) {
        hide();
        active_ = std::exchange(other.active_, false);
        message_ = std::move(other.message_);
#ifdef _WIN32
        hwnd_ = std::exchange(other.hwnd_, nullptr);
#endif
    }
    return *this;
}

OverlayNotice::~OverlayNotice() noexcept { hide(); }

void OverlayNotice::show(std::string_view message) {
    message_ = std::string{message};
    active_ = true;
}

void OverlayNotice::hide() noexcept {
    active_ = false;
#ifdef _WIN32
    if (hwnd_ != nullptr) {
        DestroyWindow(static_cast<HWND>(hwnd_));
        hwnd_ = nullptr;
    }
#endif
}

ScreensaverLease::ScreensaverLease(HookFn on_pause, HookFn on_resume)
    : on_pause_(std::move(on_pause)), on_resume_(std::move(on_resume)) {}

ScreensaverLease::ScreensaverLease(ScreensaverLease&& other) noexcept
    : paused_(std::exchange(other.paused_, false)),
      pause_count_(std::exchange(other.pause_count_, 0)), on_pause_(std::move(other.on_pause_)),
      on_resume_(std::move(other.on_resume_)) {}

ScreensaverLease& ScreensaverLease::operator=(ScreensaverLease&& other) noexcept {
    if (this != &other) {
        resume();
        paused_ = std::exchange(other.paused_, false);
        pause_count_ = std::exchange(other.pause_count_, 0);
        on_pause_ = std::move(other.on_pause_);
        on_resume_ = std::move(other.on_resume_);
    }
    return *this;
}

ScreensaverLease::~ScreensaverLease() noexcept { resume(); }

void ScreensaverLease::pause() {
    if (!paused_) {
        if (on_pause_) {
            on_pause_();
        }
#ifdef _WIN32
        else {
            SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
        }
#endif
        paused_ = true;
        ++pause_count_;
    }
}

void ScreensaverLease::resume() noexcept {
    if (paused_) {
        if (on_resume_) {
            try {
                on_resume_();
            } catch (...) {
            }
        }
#ifdef _WIN32
        else {
            SetThreadExecutionState(ES_CONTINUOUS);
        }
#endif
        paused_ = false;
    }
}

std::string ScreensaverLease::status_json() const {
    return "{\"paused\":" + std::string{paused_ ? "true" : "false"} +
           ",\"pause_count\":" + std::to_string(pause_count_) + "}";
}

McpSession::DepthGuard::DepthGuard(std::size_t& depth, std::size_t max_depth) : depth_(&depth) {
    if (depth >= max_depth) {
        depth_ = nullptr;
        throw Error(ErrorCode::InvalidArgument, "run batch nesting depth exceeded");
    }
    ++(*depth_);
}

McpSession::DepthGuard::~DepthGuard() noexcept {
    if (depth_ != nullptr && *depth_ > 0U) {
        --(*depth_);
    }
}

McpSession::McpSession(AutoGui& gui, stop::StopLatch& stop_latch, ActionLogger* logger,
                       SteadyClockFn clock_fn)
    : gui_(gui), stop_latch_(stop_latch), logger_(logger), clock_fn_(std::move(clock_fn)) {
    if (!clock_fn_) {
        clock_fn_ = []() { return std::chrono::steady_clock::now(); };
    }
}

bool McpSession::is_forbidden_stop_hotkey(const std::vector<std::string>& keys_vec) {
    bool has_ctrl = false;
    bool has_alt = false;
    bool has_f12 = false;
    for (const auto& raw : keys_vec) {
        const auto norm = keys::normalize(raw);
        if (!norm) {
            continue;
        }
        if (*norm == "ctrl" || *norm == "ctrlright") {
            has_ctrl = true;
        } else if (*norm == "alt" || *norm == "altright") {
            has_alt = true;
        } else if (*norm == "f12") {
            has_f12 = true;
        }
    }
    return has_ctrl && has_alt && has_f12;
}

bool McpSession::is_mutating_tool(std::string_view tool_name, std::string_view args_json) {
    if (tool_name == "session_status" || tool_name == "cursor_position" ||
        tool_name == "screen_size" || tool_name == "capture" || tool_name == "wait_change") {
        return false;
    }
    if (tool_name == "screensaver") {
        const auto action = mcp::Server::extract_json_string(args_json, "action");
        return action.has_value() && (*action == "pause" || *action == "stop");
    }
    return true;
}

void McpSession::invalidate_capture_proof() noexcept { active_proof_.reset(); }

void McpSession::ensure_not_cancelled(const mcp::CancelToken* cancel_token) const {
    if (cancel_token != nullptr && cancel_token->is_cancelled()) {
        throw Error(ErrorCode::Cancelled, "request cancelled");
    }
}

void McpSession::ensure_not_stopped_for_mutation(std::string_view tool_name,
                                                 std::string_view args_json) const {
    if (is_mutating_tool(tool_name, args_json)) {
        stop_latch_.check();
    }
}

CaptureProof McpSession::consume_capture_proof(std::string_view args_json) {
    const auto req_id = mcp::Server::extract_json_string(args_json, "capture_id");
    if (!req_id || req_id->empty()) {
        invalidate_capture_proof();
        throw Error(ErrorCode::InvalidArgument, "capture_id is required for pointer tools");
    }
    const auto now = clock_fn_();
    if (!active_proof_.has_value() || !active_proof_->is_valid(now) ||
        active_proof_->capture_id != *req_id) {
        invalidate_capture_proof();
        throw Error(ErrorCode::InvalidArgument, "capture_id is invalid, expired, or already used");
    }
    CaptureProof proof = *active_proof_;
    proof.consumed = true;
    active_proof_.reset();
    return proof;
}

std::string McpSession::call_tool(std::string_view tool_name, std::string_view args_json,
                                  const mcp::CancelToken* cancel_token) {
    const auto started = clock_fn_();
    if (!stop_latch_.tripped()) {
        overlay_.show("Computer use! Don't move!");
    }
    struct OverlayCleanup {
        OverlayNotice* overlay;
        const stop::StopLatch* latch;
        ~OverlayCleanup() noexcept {
            if (latch->tripped()) {
                overlay->hide();
            }
        }
    } cleanup{&overlay_, &stop_latch_};

    try {
        const std::string reply = dispatch_tool(tool_name, args_json, cancel_token);
        if (logger_ != nullptr) {
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(clock_fn_() - started)
                    .count();
            logger_->record(tool_name, args_json, true, ms);
        }
        return reply;
    } catch (const Error& e) {
        if (logger_ != nullptr) {
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(clock_fn_() - started)
                    .count();
            logger_->record(tool_name, args_json, false, ms, error_code_name(e.code()), e.what());
        }
        throw;
    } catch (const std::exception& e) {
        overlay_.hide();
        if (logger_ != nullptr) {
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(clock_fn_() - started)
                    .count();
            logger_->record(tool_name, args_json, false, ms, "internal", e.what());
        }
        throw;
    } catch (...) {
        overlay_.hide();
        if (logger_ != nullptr) {
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(clock_fn_() - started)
                    .count();
            logger_->record(tool_name, args_json, false, ms, "internal", "unknown exception");
        }
        throw;
    }
}

std::string McpSession::dispatch_tool(std::string_view tool_name, std::string_view args_json,
                                      const mcp::CancelToken* cancel_token) {
    ensure_not_cancelled(cancel_token);
    ensure_not_stopped_for_mutation(tool_name, args_json);

    const bool keeps_proof =
        (tool_name == "session_status" || tool_name == "cursor_position" ||
         tool_name == "screen_size" || tool_name == "click_at" || tool_name == "pointer_move" ||
         tool_name == "drag" || tool_name == "scroll" || tool_name == "run");
    if (!keeps_proof && tool_name != "capture") {
        invalidate_capture_proof();
    }

    if (tool_name == "session_status") {
        return handle_session_status();
    }
    if (tool_name == "cursor_position") {
        return handle_cursor_position();
    }
    if (tool_name == "screen_size") {
        return handle_screen_size();
    }
    if (tool_name == "capture") {
        return handle_capture(args_json);
    }
    if (tool_name == "click_at") {
        return handle_click_at(args_json);
    }
    if (tool_name == "pointer_move") {
        return handle_pointer_move(args_json);
    }
    if (tool_name == "drag") {
        return handle_drag(args_json);
    }
    if (tool_name == "scroll") {
        return handle_scroll(args_json);
    }
    if (tool_name == "type_text") {
        return handle_type_text(args_json);
    }
    if (tool_name == "hotkey") {
        return handle_hotkey(args_json);
    }
    if (tool_name == "wait_change") {
        return handle_wait_change(args_json, cancel_token);
    }
    if (tool_name == "screensaver") {
        return handle_screensaver(args_json);
    }
    if (tool_name == "run") {
        return handle_run(args_json, cancel_token);
    }
    invalidate_capture_proof();
    throw Error(ErrorCode::InvalidArgument, "unknown MCP tool");
}

std::string McpSession::handle_session_status() {
    std::ostringstream oss;
    oss << "{\"stopped\":" << (stop_latch_.tripped() ? "true" : "false")
        << ",\"has_capture_proof\":" << (active_proof_.has_value() ? "true" : "false")
        << ",\"run_depth\":" << depth_ << ",\"screensaver\":" << screensaver_.status_json() << "}";
    return oss.str();
}

std::string McpSession::handle_cursor_position() {
    const Point p = gui_.position();
    return "{\"x\":" + std::to_string(p.x) + ",\"y\":" + std::to_string(p.y) + "}";
}

std::string McpSession::handle_screen_size() {
    const Size s = gui_.size();
    return "{\"width\":" + std::to_string(s.width) + ",\"height\":" + std::to_string(s.height) +
           "}";
}

std::string McpSession::handle_capture(std::string_view) {
    const Screenshot shot = gui_.screenshot();
    const std::string cid = "cap-" + std::to_string(next_capture_seq_++);
    CaptureProof proof;
    proof.capture_id = cid;
    proof.created_at = clock_fn_();
    proof.image_size =
        Size{static_cast<std::int32_t>(shot.width()), static_cast<std::int32_t>(shot.height())};
    proof.target_region = Rect{0, 0, proof.image_size.width, proof.image_size.height};
    active_proof_ = proof;
    return "{\"capture_id\":\"" + cid + "\",\"width\":" + std::to_string(shot.width()) +
           ",\"height\":" + std::to_string(shot.height()) + "}";
}

std::string McpSession::handle_click_at(std::string_view args_json) {
    const CaptureProof proof = consume_capture_proof(args_json);
    const auto x = extract_json_int(args_json, "x");
    const auto y = extract_json_int(args_json, "y");
    if (!x || !y || *x < 0 || *y < 0 || *x >= proof.image_size.width ||
        *y >= proof.image_size.height) {
        throw Error(ErrorCode::InvalidArgument,
                    "click_at coordinates out of captured image bounds");
    }
    gui_.move_to(proof.target_region.left + *x, proof.target_region.top + *y);
    gui_.click();
    return "{\"ok\":true}";
}

std::string McpSession::handle_pointer_move(std::string_view args_json) {
    const CaptureProof proof = consume_capture_proof(args_json);
    const auto x = extract_json_int(args_json, "x");
    const auto y = extract_json_int(args_json, "y");
    if (!x || !y || *x < 0 || *y < 0 || *x >= proof.image_size.width ||
        *y >= proof.image_size.height) {
        throw Error(ErrorCode::InvalidArgument, "pointer_move coordinates out of bounds");
    }
    gui_.move_to(proof.target_region.left + *x, proof.target_region.top + *y);
    return "{\"ok\":true}";
}

std::string McpSession::handle_drag(std::string_view args_json) {
    const CaptureProof proof = consume_capture_proof(args_json);
    const auto x1 = extract_json_int(args_json, "x1");
    const auto y1 = extract_json_int(args_json, "y1");
    const auto x2 = extract_json_int(args_json, "x2");
    const auto y2 = extract_json_int(args_json, "y2");
    if (!x1 || !y1 || !x2 || !y2) {
        throw Error(ErrorCode::InvalidArgument, "drag requires x1, y1, x2, y2");
    }
    validate_point_in_bounds(*x1, *y1, proof.image_size, "drag start");
    validate_point_in_bounds(*x2, *y2, proof.image_size, "drag end");
    gui_.move_to(proof.target_region.left + *x1, proof.target_region.top + *y1);
    gui_.drag_to(proof.target_region.left + *x2, proof.target_region.top + *y2);
    return "{\"ok\":true}";
}

std::string McpSession::handle_scroll(std::string_view args_json) {
    (void)consume_capture_proof(args_json);
    const int dy = extract_json_int(args_json, "dy").value_or(0);
    const int dx = extract_json_int(args_json, "dx").value_or(0);
    gui_.scroll(dy, dx);
    return "{\"ok\":true}";
}

std::string McpSession::handle_type_text(std::string_view args_json) {
    const auto text = mcp::Server::extract_json_string(args_json, "text");
    if (!text) {
        throw Error(ErrorCode::InvalidArgument, "type_text requires text");
    }
    gui_.write(*text);
    return "{\"ok\":true}";
}

std::string McpSession::handle_hotkey(std::string_view args_json) {
    const auto keys_vec = extract_json_string_array(args_json, "keys");
    if (keys_vec.empty()) {
        throw Error(ErrorCode::InvalidArgument, "hotkey requires non-empty keys array");
    }
    if (is_forbidden_stop_hotkey(keys_vec)) {
        throw Error(ErrorCode::PermissionDenied,
                    "cannot synthesize emergency stop chord Ctrl+Alt+F12");
    }
    std::vector<std::string_view> views;
    views.reserve(keys_vec.size());
    for (const auto& k : keys_vec) {
        views.emplace_back(k);
    }
    gui_.hotkey(views);
    return "{\"ok\":true}";
}

std::string McpSession::handle_wait_change(std::string_view args_json,
                                           const mcp::CancelToken* cancel_token) {
    ensure_not_cancelled(cancel_token);
    const auto before = gui_.screenshot();
    const int timeout_ms =
        std::clamp(extract_json_int(args_json, "timeout_ms").value_or(50), 0, 5000);
    const auto deadline = clock_fn_() + std::chrono::milliseconds{timeout_ms};
    while (clock_fn_() < deadline) {
        ensure_not_cancelled(cancel_token);
        const auto after = gui_.screenshot();
        const FrameDiff diff = diff_frames(before, after, 0);
        if (diff.ratio > 0.0) {
            return "{\"changed\":true,\"ratio\":" + std::to_string(diff.ratio) + "}";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return "{\"changed\":false,\"ratio\":0.0}";
}

std::string McpSession::handle_screensaver(std::string_view args_json) {
    const auto action = mcp::Server::extract_json_string(args_json, "action").value_or("status");
    if (action == "status") {
        return screensaver_.status_json();
    }
    if (action == "pause") {
        screensaver_.pause();
        return screensaver_.status_json();
    }
    if (action == "resume") {
        screensaver_.resume();
        return screensaver_.status_json();
    }
    throw Error(ErrorCode::InvalidArgument, "unknown screensaver action");
}

std::string McpSession::handle_run(std::string_view args_json,
                                   const mcp::CancelToken* cancel_token) {
    DepthGuard guard(depth_);
    const auto steps = extract_json_object_array(args_json, "steps");
    if (steps.empty() || steps.size() > kMaxRunSteps) {
        throw Error(ErrorCode::InvalidArgument, "run requires 1..8 steps");
    }
    std::optional<std::string> last_capture_id;
    std::ostringstream oss;
    oss << "{\"results\":[";
    for (std::size_t i = 0; i < steps.size(); ++i) {
        ensure_not_cancelled(cancel_token);
        const auto tool = mcp::Server::extract_json_string(steps[i], "tool");
        if (!tool) {
            throw Error(ErrorCode::InvalidArgument, "run step missing tool name");
        }
        std::string step_json = steps[i];
        const std::string placeholder = "\"$last\"";
        if (const auto pos = step_json.find(placeholder); pos != std::string::npos) {
            if (!last_capture_id) {
                throw Error(ErrorCode::InvalidArgument, "$last used before any capture step");
            }
            step_json.replace(pos, placeholder.size(), "\"" + *last_capture_id + "\"");
        }
        if (i > 0) {
            oss << ',';
        }
        const std::string step_reply = call_tool(*tool, step_json, cancel_token);
        if (*tool == "capture") {
            if (const auto cid = mcp::Server::extract_json_string(step_reply, "capture_id")) {
                last_capture_id = *cid;
            }
        }
        oss << step_reply;
    }
    oss << "]}";
    return oss.str();
}

} // namespace autogui
