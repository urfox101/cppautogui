#include "capture.hpp"
#include "wic_png.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <bit>
#include <limits>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <type_traits>

namespace cppautogui::native {
namespace {

constexpr std::uint32_t min_resize_width = 256;
constexpr std::uint32_t max_resize_width = 16384;
constexpr std::uint64_t max_capture_pixels = 16ULL * 1024 * 1024;
constexpr std::uint32_t rgb_channels = 3;

using GetThreadContext = DPI_AWARENESS_CONTEXT (WINAPI*)();
using ContextsEqual = BOOL (WINAPI*)(DPI_AWARENESS_CONTEXT, DPI_AWARENESS_CONTEXT);
using SetProcessContext = BOOL (WINAPI*)(DPI_AWARENESS_CONTEXT);
using SetProcessAwareness = HRESULT (WINAPI*)(PROCESS_DPI_AWARENESS);
using GetProcessAwareness = HRESULT (WINAPI*)(HANDLE, PROCESS_DPI_AWARENESS*);

void check_hresult(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        throw std::runtime_error(std::string{operation} + " failed (HRESULT " +
                                 std::to_string(result) + ")");
    }
}

[[noreturn]] void throw_win32(DWORD error, const char* operation) {
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}

struct UnloadModule {
    void operator()(HMODULE module) const noexcept { FreeLibrary(module); }
};

template<class Function>
Function resolve(HMODULE module, const char* symbol) {
    return std::bit_cast<Function>(GetProcAddress(module, symbol));
}

bool valid_axis(std::int32_t origin, std::int32_t length) {
    return length > 0 &&
           static_cast<std::int64_t>(origin) + length - 1 <=
               std::numeric_limits<std::int32_t>::max();
}

CaptureGeometry capture_geometry(const autogui::Screenshot& screenshot, autogui::Point origin,
                                 std::optional<std::uint32_t> max_width) {
    if (max_width && (*max_width < min_resize_width || *max_width > max_resize_width)) {
        throw std::invalid_argument("max_width must be between 256 and 16384");
    }
    const auto width = screenshot.width();
    const auto height = screenshot.height();
    const auto pixel_count = static_cast<std::uint64_t>(width) * height;
    if (pixel_count == 0 || pixel_count > max_capture_pixels) {
        throw std::invalid_argument("capture dimensions must contain between 1 and 16777216 pixels");
    }
    if (screenshot.pixels().size() != pixel_count * rgb_channels) {
        throw std::invalid_argument("capture must contain exactly three RGB bytes per pixel");
    }
    const auto source_width = static_cast<std::int32_t>(width);
    const auto source_height = static_cast<std::int32_t>(height);
    if (!valid_axis(origin.x, source_width) || !valid_axis(origin.y, source_height)) {
        throw std::invalid_argument("capture desktop coordinates exceed the int32 range");
    }
    const auto image_width = std::min(width, max_width.value_or(width));
    const auto image_height = std::max<std::uint64_t>(
        1, (static_cast<std::uint64_t>(height) * image_width + width / 2) / width);
    return {{origin.x, origin.y, source_width, source_height},
            {static_cast<std::int32_t>(image_width), static_cast<std::int32_t>(image_height)}};
}

std::optional<DpiAwareness> thread_monitor_awareness(HMODULE user32) {
    const auto get_context = resolve<GetThreadContext>(
        user32, "GetThreadDpiAwarenessContext");
    const auto contexts_equal = resolve<ContextsEqual>(
        user32, "AreDpiAwarenessContextsEqual");
    if (get_context && contexts_equal) {
        const auto context = get_context();
        if (contexts_equal(context, DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
            return DpiAwareness::per_monitor_v2;
        }
        if (contexts_equal(context, DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE)) {
            return DpiAwareness::per_monitor_v1;
        }
    }
    return std::nullopt;
}

} // namespace

EncodedCapture encode_capture_png(const autogui::Screenshot& screenshot, autogui::Point origin,
                                  std::optional<std::uint32_t> max_width) {
    const auto geometry = capture_geometry(screenshot, origin, max_width);
    return {geometry, wic_png::encode(screenshot, geometry.image, wic_png::Encoding::legacy)};
}

autogui::Point map_image_point(const CaptureGeometry& geometry, autogui::Point point) {
    const auto& source = geometry.source;
    const auto& image = geometry.image;
    if (!valid_axis(source.left, source.width) || !valid_axis(source.top, source.height) ||
        image.width <= 0 || image.height <= 0 ||
        image.width > source.width || image.height > source.height) {
        throw std::invalid_argument("invalid capture geometry");
    }
    if (point.x < 0 || point.x >= image.width || point.y < 0 || point.y >= image.height) {
        throw std::out_of_range("point is outside the encoded image");
    }
    const auto map_axis = [](std::int32_t coordinate, std::int32_t from, std::int32_t to) {
        const auto center = 2 * static_cast<std::int64_t>(coordinate) + 1;
        return static_cast<std::int32_t>(center * to / (2 * static_cast<std::int64_t>(from)));
    };
    return {source.left + map_axis(point.x, image.width, source.width),
            source.top + map_axis(point.y, image.height, source.height)};
}

DpiAwareness initialize_process_dpi() {
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) {
        throw_win32(GetLastError(), "GetModuleHandleW(user32.dll)");
    }
    if (const auto set_context = resolve<SetProcessContext>(
            user32, "SetProcessDpiAwarenessContext")) {
        if (set_context(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
            return DpiAwareness::per_monitor_v2;
        }
        const auto v2_error = GetLastError();
        if (v2_error == ERROR_INVALID_PARAMETER) {
            if (set_context(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE)) {
                return DpiAwareness::per_monitor_v1;
            }
            const auto v1_error = GetLastError();
            if (const auto awareness = thread_monitor_awareness(user32)) {
                return *awareness;
            }
            throw_win32(v1_error, "SetProcessDpiAwarenessContext (per-monitor v1)");
        }
        if (const auto awareness = thread_monitor_awareness(user32)) {
            return *awareness;
        }
        throw_win32(v2_error, "SetProcessDpiAwarenessContext (per-monitor v2)");
    }

    const std::unique_ptr<std::remove_pointer_t<HMODULE>, UnloadModule> shcore{
        LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
    if (shcore) {
        const auto set_awareness = resolve<SetProcessAwareness>(
            shcore.get(), "SetProcessDpiAwareness");
        const auto get_awareness = resolve<GetProcessAwareness>(
            shcore.get(), "GetProcessDpiAwareness");
        if (set_awareness && get_awareness) {
            const auto result = set_awareness(PROCESS_PER_MONITOR_DPI_AWARE);
            if (SUCCEEDED(result)) {
                return DpiAwareness::per_monitor_v1;
            }
            PROCESS_DPI_AWARENESS awareness{};
            if (result == E_ACCESSDENIED && SUCCEEDED(get_awareness(nullptr, &awareness)) &&
                awareness == PROCESS_PER_MONITOR_DPI_AWARE) {
                return DpiAwareness::per_monitor_v1;
            }
            check_hresult(result, "SetProcessDpiAwareness");
        }
    }
    if (SetProcessDPIAware() || IsProcessDPIAware()) {
        return DpiAwareness::system;
    }
    throw_win32(GetLastError(), "SetProcessDPIAware");
}

} // namespace cppautogui::native
