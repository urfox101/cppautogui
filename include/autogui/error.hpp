#pragma once

#include <stdexcept>
#include <string>
#include <string_view>

namespace autogui {

enum class ErrorCode {
    FailSafe,
    Stopped,
    ImageNotFound,
    UnsupportedPlatform,
    FeatureDisabled,
    InvalidArgument,
    PermissionDenied,
    WindowNotFound,
    ElementNotFound,
    AmbiguousElement,
    Input,
    Screenshot,
    Clipboard,
    Uia,
    Io,
    Cancelled,
};

class Error final : public std::runtime_error {
public:
    Error(ErrorCode code, std::string message)
        : std::runtime_error(std::move(message)), code_(code) {}

    [[nodiscard]] ErrorCode code() const noexcept { return code_; }

private:
    ErrorCode code_;
};

[[nodiscard]] inline const char* error_code_name(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::FailSafe:
            return "fail_safe";
        case ErrorCode::Stopped:
            return "stopped";
        case ErrorCode::ImageNotFound:
            return "image_not_found";
        case ErrorCode::UnsupportedPlatform:
            return "unsupported_platform";
        case ErrorCode::FeatureDisabled:
            return "feature_disabled";
        case ErrorCode::InvalidArgument:
            return "invalid_argument";
        case ErrorCode::PermissionDenied:
            return "permission_denied";
        case ErrorCode::WindowNotFound:
            return "window_not_found";
        case ErrorCode::ElementNotFound:
            return "element_not_found";
        case ErrorCode::AmbiguousElement:
            return "ambiguous_element";
        case ErrorCode::Input:
            return "input";
        case ErrorCode::Screenshot:
            return "screenshot";
        case ErrorCode::Clipboard:
            return "clipboard";
        case ErrorCode::Uia:
            return "uia";
        case ErrorCode::Io:
            return "io";
        case ErrorCode::Cancelled:
            return "cancelled";
    }
    return "unknown";
}

}  // namespace autogui
