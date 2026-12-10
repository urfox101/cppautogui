#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <tmmintrin.h>

#include "display.hpp"

#include <autogui/dpi.hpp>
#include <autogui/error.hpp>

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace cppautogui::native::parity {
namespace {

using autogui::Error;
using autogui::ErrorCode;
using autogui::Rect;

[[noreturn]] void screenshot_error(const std::string& what) {
    throw Error(ErrorCode::Screenshot, what);
}

std::string last_error_text() {
    return std::system_category().message(static_cast<int>(GetLastError()));
}

std::string utf8(const wchar_t* text, std::size_t max_chars) {
    const auto length = static_cast<int>(std::find(text, text + max_chars, L'\0') - text);
    if (length == 0) {
        return {};
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(std::max(bytes, 0)), '\0');
    if (bytes > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), bytes, nullptr, nullptr);
    }
    return out;
}

MONITORINFOEXW monitor_info(HMONITOR monitor) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        screenshot_error("GetMonitorInfoW: " + last_error_text());
    }
    return info;
}

// xcap utils::get_monitor_config: the target device name of the active path
// whose source GDI device is this monitor.
std::optional<std::string> config_friendly_name(const MONITORINFOEXW& info) {
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) !=
        ERROR_SUCCESS) {
        return std::nullopt;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                           modes.data(), nullptr) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    paths.resize(path_count);
    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) {
            continue;
        }
        if (utf8(source.viewGdiDeviceName, std::size(source.viewGdiDeviceName)) !=
            utf8(info.szDevice, std::size(info.szDevice))) {
            continue;
        }
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = path.sourceInfo.adapterId;
        target.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS) {
            continue;
        }
        return utf8(target.monitorFriendlyDeviceName, std::size(target.monitorFriendlyDeviceName));
    }
    return std::nullopt;
}

// rsautogui Display::describe over xcap's ImplMonitor accessors.
Display describe(HMONITOR monitor) {
    const auto info = monitor_info(monitor);
    const auto id = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(monitor));
    auto name = utf8(info.szDevice, std::size(info.szDevice));
    // Friendly labels are optional metadata; xcap falls back to this label.
    auto friendly = config_friendly_name(info).value_or(std::string{});
    if (friendly.empty()) {
        friendly = "Unknown Monitor " + std::to_string(id);
    }
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)) {
        screenshot_error("EnumDisplaySettingsW: " + last_error_text());
    }
    constexpr auto int_max = static_cast<DWORD>(std::numeric_limits<std::int32_t>::max());
    if (mode.dmPelsWidth > int_max) {
        throw Error(ErrorCode::InvalidArgument, "display width overflow");
    }
    if (mode.dmPelsHeight > int_max) {
        throw Error(ErrorCode::InvalidArgument, "display height overflow");
    }
    const auto width = static_cast<std::int32_t>(mode.dmPelsWidth);
    const auto height = static_cast<std::int32_t>(mode.dmPelsHeight);
    if (width <= 0 || height <= 0) {
        screenshot_error("display has no active mode");
    }
    const Rect bounds{mode.dmPosition.x, mode.dmPosition.y, width, height};
    return Display{id, std::move(name), std::move(friendly), bounds,
                   info.dwFlags == MONITORINFOF_PRIMARY};
}

BOOL CALLBACK collect_monitor(HMONITOR monitor, HDC, LPRECT, LPARAM state) {
    reinterpret_cast<std::vector<HMONITOR>*>(state)->push_back(monitor);
    return TRUE;
}

std::vector<HMONITOR> monitors() {
    std::vector<HMONITOR> handles;
    if (!EnumDisplayMonitors(nullptr, nullptr, collect_monitor,
                             reinterpret_cast<LPARAM>(&handles))) {
        screenshot_error("EnumDisplayMonitors: " + last_error_text());
    }
    return handles;
}

// Owning wrappers for the GDI objects of one capture.
class WindowDc {
  public:
    explicit WindowDc(HWND window) : window_(window), dc_(GetWindowDC(window)) {
        if (!dc_) {
            screenshot_error("GetWindowDC: " + last_error_text());
        }
    }
    ~WindowDc() { ReleaseDC(window_, dc_); }
    WindowDc(const WindowDc&) = delete;
    WindowDc& operator=(const WindowDc&) = delete;
    [[nodiscard]] HDC get() const noexcept { return dc_; }

  private:
    HWND window_;
    HDC dc_;
};

struct DeleteDc {
    void operator()(HDC dc) const noexcept { DeleteDC(dc); }
};
struct DeleteGdiObject {
    void operator()(HBITMAP object) const noexcept { DeleteObject(object); }
};
using MemoryDc = std::unique_ptr<std::remove_pointer_t<HDC>, DeleteDc>;
using Bitmap = std::unique_ptr<std::remove_pointer_t<HBITMAP>, DeleteGdiObject>;

class Selection {
  public:
    Selection(HDC dc, HGDIOBJ object) : dc_(dc), previous_(SelectObject(dc, object)) {}
    ~Selection() { SelectObject(dc_, previous_); }
    Selection(const Selection&) = delete;
    Selection& operator=(const Selection&) = delete;

  private:
    HDC dc_;
    HGDIOBJ previous_;
};

// xcap gdi::capture_monitor: BitBlt from the desktop window DC at virtual
// desktop coordinates, then top-down 32-bit DIB to RGB.
autogui::Screenshot blit(Rect region) {
    const HWND desktop = GetDesktopWindow();
    const WindowDc source{desktop};
    const MemoryDc memory{CreateCompatibleDC(source.get())};
    if (!memory) {
        screenshot_error("CreateCompatibleDC: " + last_error_text());
    }
    const Bitmap bitmap{CreateCompatibleBitmap(source.get(), region.width, region.height)};
    if (!bitmap) {
        screenshot_error("CreateCompatibleBitmap: " + last_error_text());
    }
    const auto width = static_cast<std::size_t>(region.width);
    const auto height = static_cast<std::size_t>(region.height);
    std::vector<std::uint8_t> bgra(width * height * 4);
    {
        const Selection selected{memory.get(), bitmap.get()};
        if (!BitBlt(memory.get(), 0, 0, region.width, region.height, source.get(), region.left,
                    region.top, SRCCOPY)) {
            screenshot_error("BitBlt: " + last_error_text());
        }
    }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = region.width;
    info.bmiHeader.biHeight = -region.height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    if (GetDIBits(memory.get(), bitmap.get(), 0, static_cast<UINT>(region.height), bgra.data(),
                  &info, DIB_RGB_COLORS) == 0) {
        screenshot_error("Get RGBA data failed");
    }
    std::vector<std::uint8_t> rgb(width * height * 3);
    bgra_to_rgb(bgra.data(), width * height, rgb.data());
    return autogui::Screenshot(static_cast<std::uint32_t>(region.width),
                               static_cast<std::uint32_t>(region.height), std::move(rgb));
}

bool fits_inside(Rect region, Rect bounds) noexcept {
    const auto right = static_cast<std::int64_t>(region.left) + region.width;
    const auto bottom = static_cast<std::int64_t>(region.top) + region.height;
    return region.width > 0 && region.height > 0 && region.left >= bounds.left &&
           region.top >= bounds.top &&
           right <= static_cast<std::int64_t>(bounds.left) + bounds.width &&
           bottom <= static_cast<std::int64_t>(bounds.top) + bounds.height;
}

} // namespace

Display::Display(std::uint32_t id, std::string name, std::string friendly_name, Rect bounds,
                 bool primary)
    : id_(id), name_(std::move(name)), friendly_name_(std::move(friendly_name)), bounds_(bounds),
      primary_(primary) {}

std::vector<Display> Display::all() {
    const autogui::DpiGuard dpi;
    std::vector<Display> displays;
    for (const HMONITOR monitor : monitors()) {
        displays.push_back(describe(monitor));
    }
    return displays;
}

bool Display::contains(autogui::Point point) const noexcept {
    const auto x = static_cast<std::int64_t>(point.x);
    const auto y = static_cast<std::int64_t>(point.y);
    return x >= bounds_.left && y >= bounds_.top &&
           x < static_cast<std::int64_t>(bounds_.left) + bounds_.width &&
           y < static_cast<std::int64_t>(bounds_.top) + bounds_.height;
}

void Display::validate() const {
    const autogui::DpiGuard dpi;
    for (const HMONITOR monitor : monitors()) {
        const auto current = describe(monitor);
        if (current.id_ == id_ && current.name_ == name_ && current.bounds_ == bounds_ &&
            current.primary_ == primary_) {
            return;
        }
    }
    screenshot_error("selected display disconnected or changed; enumerate displays again");
}

autogui::Screenshot Display::capture(Rect region) const {
    // Rust: width/height <= 0 or region.intersect(bounds) != Some(region).
    if (!fits_inside(region, bounds_)) {
        throw Error(ErrorCode::InvalidArgument,
                    "capture region must fit inside the selected display");
    }
    const autogui::DpiGuard dpi;
    validate();
    auto frame = blit(region);
    validate();
    if (frame.width() != static_cast<std::uint32_t>(region.width) ||
        frame.height() != static_cast<std::uint32_t>(region.height)) {
        screenshot_error("display changed during capture; enumerate again");
    }
    return frame;
}

void move_cursor_desktop(autogui::Point point) {
    const autogui::DpiGuard dpi;
    // The same physical-pixel bounds as capture, including negative origins;
    // GetSystemMetrics is not used because it is DPI-virtualized.
    const auto displays = Display::all();
    if (std::none_of(displays.begin(), displays.end(),
                     [point](const Display& d) { return d.contains(point); })) {
        throw Error(ErrorCode::InvalidArgument, "point is outside active displays");
    }
    auto left = std::numeric_limits<std::int64_t>::max();
    auto top = std::numeric_limits<std::int64_t>::max();
    auto right = std::numeric_limits<std::int64_t>::min();
    auto bottom = std::numeric_limits<std::int64_t>::min();
    for (const auto& display : displays) {
        const auto b = display.bounds();
        left = std::min<std::int64_t>(left, b.left);
        top = std::min<std::int64_t>(top, b.top);
        right = std::max(right, static_cast<std::int64_t>(b.left) + b.width);
        bottom = std::max(bottom, static_cast<std::int64_t>(b.top) + b.height);
    }
    const auto normalize = [](std::int32_t value, std::int64_t origin, std::int64_t extent) {
        const auto relative = static_cast<std::int64_t>(value) - origin;
        if (extent <= 0 || relative < 0 || relative >= extent) {
            throw Error(ErrorCode::InvalidArgument, "point is outside the virtual desktop");
        }
        // Aim at the centre of the pixel's normalized interval; callers still
        // read the cursor back before sending a click.
        return static_cast<LONG>(std::min<std::int64_t>((relative * 65536 + 32768) / extent, 65535));
    };
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = normalize(point.x, left, right - left);
    input.mi.dy = normalize(point.y, top, bottom - top);
    input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    if (SendInput(1, &input, sizeof(INPUT)) != 1) {
        throw Error(ErrorCode::Input, "virtual desktop SendInput failed: " + last_error_text());
    }
}

namespace {

// Four pixels per shuffle; each 16-byte store writes 12 RGB bytes and 4 that
// the next store overwrites, so the loop stops 6 pixels short of the end.
__attribute__((target("ssse3"))) std::size_t bgra_to_rgb_ssse3(const std::uint8_t* bgra,
                                                              std::size_t pixels,
                                                              std::uint8_t* rgb) noexcept {
    const __m128i order = _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
    std::size_t i = 0;
    for (; i + 6 <= pixels; i += 4) {
        const __m128i in = _mm_loadu_si128(reinterpret_cast<const __m128i*>(bgra + 4 * i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(rgb + 3 * i), _mm_shuffle_epi8(in, order));
    }
    return i;
}

} // namespace

void bgra_to_rgb(const std::uint8_t* bgra, std::size_t pixels, std::uint8_t* rgb) noexcept {
    static const bool ssse3 = __builtin_cpu_supports("ssse3") != 0;
    std::size_t i = ssse3 ? bgra_to_rgb_ssse3(bgra, pixels, rgb) : 0;
    for (; i < pixels; ++i) {
        rgb[3 * i] = bgra[4 * i + 2];
        rgb[3 * i + 1] = bgra[4 * i + 1];
        rgb[3 * i + 2] = bgra[4 * i];
    }
}

} // namespace cppautogui::native::parity
