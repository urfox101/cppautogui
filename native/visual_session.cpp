#include "visual_session.hpp"

#include "capture.hpp"
#include "catalog.hpp"

#include <autogui/mcp_session.hpp>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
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
          session_(gui_, stop_, &logger_) {
        stop_.arm();
    }

    json call(const std::string& name, const json& arguments) {
        try {
            auto result = dispatch(name, arguments, 0);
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
                {"isError", false},
            };
        } catch (const Error& error) {
            return error_result(autogui::error_code_name(error.code()), error.what());
        } catch (const std::invalid_argument& error) {
            return error_result("invalid_argument", error.what());
        } catch (const std::exception&) {
            return error_result("internal", "Tool execution failed");
        }
    }

  private:
    struct ImageProof {
        std::string token;
        CaptureGeometry geometry;
    };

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
            result["has_capture_proof"] = proof_ready();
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
                auto result = dispatch(name, step_arguments, depth + 1);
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
};

VisualSession::VisualSession() : impl_(std::make_unique<Impl>(std::make_unique<CaptureBackend>())) {}
VisualSession::~VisualSession() = default;

json VisualSession::call(const std::string& name, const json& arguments) {
    return impl_->call(name, arguments);
}

} // namespace cppautogui::native
