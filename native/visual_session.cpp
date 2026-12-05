#include "visual_session.hpp"

#include "capture.hpp"
#include "catalog.hpp"
#include "parity/errors.hpp"
#include "parity/cua_tools.hpp"
#include "parity/session.hpp"

#include <autogui/mcp_session.hpp>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace cppautogui::native {
namespace {

using nlohmann::json;
using autogui::Error;
using autogui::ErrorCode;

class CaptureBackend final : public autogui::Backend {
  public:
    struct Request {
        std::optional<std::uint32_t> max_width;
        std::optional<EncodedCapture> encoded;
    };

    [[nodiscard]] autogui::Point mouse_pos() const override { return backend_->mouse_pos(); }
    void move_mouse(autogui::Point point) override { backend_->move_mouse(point); }
    void button(autogui::MouseButton button, bool down) override { backend_->button(button, down); }
    void scroll(std::int32_t dy, std::int32_t dx) override { backend_->scroll(dy, dx); }
    void key(std::string_view name, bool down) override { backend_->key(name, down); }
    void text(std::string_view value) override { backend_->text(value); }
    [[nodiscard]] autogui::Size screen_size() const override { return backend_->screen_size(); }

    [[nodiscard]] autogui::Screenshot capture(std::optional<autogui::Rect> region) const override {
        auto frame = backend_->capture(region);
        if (request) {
            const auto origin = region ? autogui::Point{region->left, region->top} : autogui::Point{};
            try {
                request->encoded = encode_capture_png(frame, origin, request->max_width);
            } catch (const std::exception& error) {
                throw Error(ErrorCode::Screenshot, error.what());
            }
        }
        return frame;
    }

    mutable std::optional<Request> request;

  private:
    std::unique_ptr<autogui::Backend> backend_ = autogui::make_default_backend();
};

struct ToolResult {
    json data;
    std::optional<std::string> png_base64;
    bool is_error{false};

    ToolResult(json data, std::optional<std::string> image = std::nullopt)
        : data(std::move(data)), png_base64(std::move(image)) {}
};


json error_result(std::string_view code, std::string_view message) {
    return {
        {"content", json::array({{{"type", "text"}, {"text", message}}})},
        {"structuredContent", {{"code", code}}},
        {"isError", true},
    };
}

bool requires_capture(const std::string& name) {
    return name == "click_at" || name == "pointer_move" || name == "drag" || name == "scroll";
}

// Each call takes exactly one of two routes. The parity route implements the
// rsautogui 3e52013 contract for all 27 of its tools. The legacy route keeps
// the cppautogui 0.3.2 argument shapes (primary-monitor capture and pointer
// input, flattened run steps, screen_size) working unchanged.
enum class Route { legacy, parity };

bool has(const json& arguments, const char* key) {
    return arguments.is_object() && arguments.contains(key);
}

bool has_any(const json& arguments, std::initializer_list<const char*> keys) {
    for (const auto* key : keys) {
        if (has(arguments, key)) return true;
    }
    return false;
}

Route route_of(const std::string& name, const json& arguments) {
    if (!parity::Session::handles(name)) {
        return Route::legacy; // screen_size, and unknown names for the legacy error
    }
    if (name == "capture" || requires_capture(name)) {
        return has_any(arguments, {"target", "display"}) ? Route::parity : Route::legacy;
    }
    if (name == "wait_change") {
        return has_any(arguments, {"target", "display", "region", "threshold", "tolerance",
                                   "settle_ms", "timeout"})
                   ? Route::parity : Route::legacy;
    }
    if (name == "type_text") {
        return has(arguments, "target") ? Route::parity : Route::legacy;
    }
    if (name == "hotkey") {
        return has_any(arguments, {"target", "presses"}) ? Route::parity : Route::legacy;
    }
    if (name == "screensaver") {
        return has(arguments, "action") ? Route::parity : Route::legacy;
    }
    if (name == "run") {
        // rsautogui steps carry their arguments in "arguments"; 0.3.2 steps are flattened.
        if (has_any(arguments, {"image", "settle_ms"})) return Route::parity;
        if (has(arguments, "steps") && arguments.at("steps").is_array()) {
            for (const auto& step : arguments.at("steps")) {
                if (has(step, "arguments")) return Route::parity;
            }
        }
        return Route::legacy;
    }
    return Route::parity;
}

// Tools that leave the latest capture proof usable (rsautogui Session::dispatch,
// plus the read-only screen_size extension).
bool preserves_proof(const std::string& name) {
    return requires_capture(name) || name == "drag_path" || name == "cursor_position"
        || name == "session_status" || name == "run" || name == "screen_size"
        || parity::cua_preserves_proof(name);
}

} // namespace

std::filesystem::path action_log_directory() {
    if (const auto* local = _wgetenv(L"LOCALAPPDATA"); local && *local) {
        return std::filesystem::path(local) / L"AutoGui" / L"logs";
    }
    return std::filesystem::path(L"cppautogui") / L"logs";
}

class VisualSession::Impl {
  public:
    explicit Impl(std::unique_ptr<CaptureBackend> backend)
        : backend_(*backend), gui_(std::move(backend)), logger_(action_log_directory()),
          session_(gui_, stop_, &logger_), parity_(gui_, stop_) {
        stop_.arm();
    }

    json call(const std::string& name, const json& arguments) {
        const bool parity_route = route_of(name, arguments) == Route::parity;
        try {
            auto result = dispatch_any(name, arguments, 0);
            auto content = json::array({{{"type", "text"}, {"text", result.data.dump()}}});
            if (result.png_base64) {
                content.push_back({
                    {"type", "image"},
                    {"data", std::move(*result.png_base64)},
                    {"mimeType", "image/png"},
                });
            }
            return {
                {"content", std::move(content)},
                {"structuredContent", std::move(result.data)},
                {"isError", result.is_error},
            };
        } catch (...) {
            if (parity_route) {
                // rsautogui error contract: stable code, message, hint, retryable.
                return parity::error_result(std::current_exception());
            }
            return legacy_error(std::current_exception());
        }
    }

  private:
    static json legacy_error(const std::exception_ptr& failure) {
        try {
            std::rethrow_exception(failure);
        } catch (const Error& error) {
            return error_result(autogui::error_code_name(error.code()), error.what());
        } catch (const std::invalid_argument& error) {
            return error_result("invalid_argument", error.what());
        } catch (const std::exception&) {
            return error_result("internal", "Tool execution failed");
        } catch (...) {
            return error_result("internal", "Tool execution failed");
        }
    }

    struct ImageProof {
        std::string token;
        CaptureGeometry geometry;
    };

    void drop_legacy_proof() noexcept {
        session_.invalidate_capture_proof();
        image_proof_.reset();
    }

    // One authority for both kinds of proof: only the latest capture is ever
    // usable, a pointer attempt on one route consumes the other route's proof,
    // and any tool that can change focus, pixels or references clears both.
    void settle_proofs(const std::string& name, Route route) noexcept {
        const bool pointer = requires_capture(name) || name == "drag_path";
        if (!pointer && preserves_proof(name)) return;
        if (route == Route::parity) {
            drop_legacy_proof(); // parity::Session::call applies the same rule to its own proof
        } else {
            parity_.capture.reset();
        }
    }

    bool parity_proof_ready() const {
        return parity_.capture
            && parity_.now() - parity_.capture->taken < std::chrono::seconds{60};
    }

    ToolResult dispatch_any(const std::string& name, const json& arguments, std::size_t depth) {
        const auto route = route_of(name, arguments);
        settle_proofs(name, route);
        if (route == Route::legacy) {
            return dispatch(name, arguments, depth);
        }
        const auto started = std::chrono::steady_clock::now();
        const auto log = [&](bool ok, std::string_view code = {}) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
            // Arguments may hold typed or pasted text; record none of them.
            logger_.record(name, "{}", ok, elapsed.count(), code);
        };
        try {
            auto result = parity_.call(name, arguments);
            if (name == "session_status" || name == "cursor_position") {
                // Keep the fields 0.3.2 clients read next to the rsautogui ones.
                const auto legacy = invoke(name, json::object());
                for (const auto& [key, value] : legacy.items()) {
                    if (!result.data.contains(key)) result.data[key] = value;
                }
            }
            if (name == "session_status") {
                result.data["run_depth"] = depth;
                result.data["has_capture_proof"] = proof_ready() || parity_proof_ready();
            }
            const auto code = result.is_error ? result.data.value("code", std::string{}) : std::string{};
            log(!result.is_error, code);
            ToolResult converted(std::move(result.data), std::move(result.png_base64));
            converted.is_error = result.is_error;
            return converted;
        } catch (...) {
            log(false, parity::report(std::current_exception()).code);
            throw;
        }
    }

    ToolResult dispatch(const std::string& name, const json& arguments, std::size_t depth) {
        try {
            validate_arguments(name, arguments);
        } catch (const std::invalid_argument&) {
            if (requires_capture(name) && proof_ready() && arguments.is_object()
                && arguments.contains("capture_id") && arguments.at("capture_id") == image_proof_->token) {
                session_.invalidate_capture_proof();
                image_proof_.reset();
            }
            throw;
        }
        if (name == "capture") {
            return capture(arguments);
        }
        if (name == "run") {
            return run(arguments, depth);
        }
        if (requires_capture(name)) {
            return pointer(name, arguments);
        }
        auto result = invoke(name, arguments);
        if (name == "session_status") {
            result["run_depth"] = depth;
            result["has_capture_proof"] = proof_ready() || parity_proof_ready();
        }
        return ToolResult(std::move(result));
    }

    json invoke(const std::string& name, const json& arguments) {
        return json::parse(session_.call_tool(name, arguments.dump()));
    }

    bool proof_ready() const {
        const auto& proof = session_.active_capture_proof();
        return image_proof_ && proof && proof->capture_id == image_proof_->token
            && proof->is_valid(std::chrono::steady_clock::now());
    }

    ToolResult capture(const json& arguments) {
        session_.invalidate_capture_proof();
        image_proof_.reset();
        constexpr std::uint64_t max_pixels = 16'777'216;
        const auto size = backend_.screen_size();
        if (size.width <= 0 || size.height <= 0
            || static_cast<std::uint64_t>(size.width) * size.height > max_pixels) {
            throw Error(ErrorCode::Screenshot, "Primary monitor exceeds the 16,777,216-pixel capture limit");
        }
        auto& pending = backend_.request.emplace();
        if (arguments.contains("max_width")) {
            pending.max_width = arguments.at("max_width").get<std::uint32_t>();
        }
        try {
            auto result = invoke("capture", json::object());
            if (!pending.encoded) {
                throw Error(ErrorCode::Screenshot, "Screenshot could not be encoded");
            }
            auto& image = *pending.encoded;
            const auto token = result.at("capture_id").get<std::string>();
            const auto& sdk_proof = session_.active_capture_proof();
            const auto current_size = backend_.screen_size();
            if (!sdk_proof || sdk_proof->capture_id != token
                || image.geometry.source != sdk_proof->target_region
                || current_size != autogui::Size{image.geometry.source.width, image.geometry.source.height}) {
                throw Error(ErrorCode::Screenshot, "Primary monitor changed during capture");
            }
            const auto& source = image.geometry.source;
            const auto& size = image.geometry.image;
            result["image"] = {{"width", size.width}, {"height", size.height}};
            result["region"] = {
                {"left", source.left}, {"top", source.top},
                {"width", source.width}, {"height", source.height},
            };
            result["scale"] = static_cast<double>(size.width) / source.width;
            result["single_use"] = true;
            result["expires_in_seconds"] = autogui::kDefaultCaptureProofTtl.count();
            image_proof_ = ImageProof{token, image.geometry};
            auto png = std::move(image.png_base64);
            backend_.request.reset();
            return ToolResult(std::move(result), std::move(png));
        } catch (...) {
            backend_.request.reset();
            session_.invalidate_capture_proof();
            image_proof_.reset();
            throw;
        }
    }

    ToolResult pointer(const std::string& name, json arguments) {
        if (!proof_ready() || arguments.at("capture_id") != image_proof_->token) {
            constexpr auto message = "capture_id is invalid, expired, or already used";
            logger_.record(name, arguments.dump(), false, 0, "invalid_argument", message);
            throw Error(ErrorCode::InvalidArgument, message);
        }
        const auto geometry = image_proof_->geometry;
        const auto expected_size = autogui::Size{geometry.source.width, geometry.source.height};
        if (backend_.screen_size() != expected_size) {
            session_.invalidate_capture_proof();
            image_proof_.reset();
            throw Error(ErrorCode::InvalidArgument, "Primary monitor size changed; capture again");
        }
        // The SDK expects capture-relative coordinates. This primary-monitor capture
        // starts at (0, 0), so mapped source coordinates use the same origin.
        const auto map = [&geometry, &arguments](const char* x_key, const char* y_key) {
            const auto point = map_image_point(
                geometry, {arguments.at(x_key).get<std::int32_t>(), arguments.at(y_key).get<std::int32_t>()});
            arguments[x_key] = point.x;
            arguments[y_key] = point.y;
        };
        try {
            if (name == "drag") {
                map("x1", "y1");
                map("x2", "y2");
            } else if (name != "scroll") {
                map("x", "y");
            }
        } catch (const std::out_of_range&) {
            session_.invalidate_capture_proof();
            image_proof_.reset();
            logger_.record(name, "{}", false, 0, "invalid_argument");
            throw Error(ErrorCode::InvalidArgument, "Coordinates are outside the captured image");
        }
        return ToolResult(invoke(name, arguments));
    }

    ToolResult run(const json& arguments, std::size_t depth) {
        const auto started = std::chrono::steady_clock::now();
        const auto log = [&](bool ok, std::string_view error_code = {}) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
            // The SDK logger records run as a redacted byte count. Supply no step text.
            logger_.record("run", "{}", ok, elapsed.count(), error_code);
        };
        try {
            if (depth >= autogui::kMaxRunNestingDepth) {
                throw Error(ErrorCode::InvalidArgument, "run batch nesting depth exceeded");
            }
            ToolResult batch(json{{"results", json::array()}});
            std::optional<std::string> last_capture;
            for (const auto& step : arguments.at("steps")) {
                auto step_arguments = step;
                const auto name = step_arguments.at("tool").get<std::string>();
                step_arguments.erase("tool");
                if (requires_capture(name) && step_arguments.contains("capture_id")
                    && step_arguments.at("capture_id") == "$last") {
                    if (!last_capture) {
                        throw Error(ErrorCode::InvalidArgument, "$last used before any capture step");
                    }
                    step_arguments["capture_id"] = *last_capture;
                }
                auto result = dispatch_any(name, step_arguments, depth + 1);
                if (name == "capture") {
                    last_capture = result.data.at("capture_id").get<std::string>();
                }
                if (result.png_base64) {
                    batch.png_base64 = std::move(result.png_base64);
                }
                batch.data["results"].push_back(std::move(result.data));
            }
            log(true);
            return batch;
        } catch (const Error& error) {
            log(false, autogui::error_code_name(error.code()));
            throw;
        } catch (const std::invalid_argument&) {
            log(false, "invalid_argument");
            throw;
        } catch (...) {
            log(false, "internal");
            throw;
        }
    }

    CaptureBackend& backend_;
    autogui::AutoGui gui_;
    autogui::stop::StopLatch stop_;
    autogui::ActionLogger logger_;
    autogui::McpSession session_;
    std::optional<ImageProof> image_proof_;
    parity::Session parity_;
};

VisualSession::VisualSession() : impl_(std::make_unique<Impl>(std::make_unique<CaptureBackend>())) {}
VisualSession::~VisualSession() = default;

json VisualSession::call(const std::string& name, const json& arguments) {
    return impl_->call(name, arguments);
}

} // namespace cppautogui::native
