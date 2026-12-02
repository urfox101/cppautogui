#include "autogui/backend.hpp"

#include <algorithm>
#include <array>

#include "autogui/error.hpp"
#include "autogui/keys.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace autogui {

namespace {
const char* button_label(MouseButton b) noexcept {
    switch (b) {
    case MouseButton::Left:
        return "Left";
    case MouseButton::Right:
        return "Right";
    case MouseButton::Middle:
        return "Middle";
    }
    return "Left";
}
} // namespace

FakeBackend::FakeBackend(std::int32_t width, std::int32_t height)
    : pos_{width / 2, height / 2}, size_{width, height},
      screen_(Screenshot::solid(static_cast<std::uint32_t>(std::max(0, width)),
                                static_cast<std::uint32_t>(std::max(0, height)), Rgb{0, 0, 0})) {}

Point FakeBackend::mouse_pos() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pos_;
}

void FakeBackend::move_mouse(Point p) {
    std::lock_guard<std::mutex> lock(mutex_);
    pos_ = p;
    events_.push_back("move " + std::to_string(p.x) + "," + std::to_string(p.y));
}

void FakeBackend::button(MouseButton b, bool down) {
    record(std::string{"button "} + button_label(b) + (down ? " down" : " up"));
}

void FakeBackend::scroll(std::int32_t dy, std::int32_t dx) {
    record("scroll dy=" + std::to_string(dy) + " dx=" + std::to_string(dx));
}

void FakeBackend::key(std::string_view name, bool down) {
    const auto canonical = keys::normalize(name);
    if (!canonical) {
        throw Error(ErrorCode::InvalidArgument, "unknown key");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (down) {
        held_.push_back(*canonical);
        events_.push_back(*canonical + " down");
    } else {
        std::erase(held_, *canonical);
        events_.push_back(*canonical + " up");
    }
}

void FakeBackend::text(std::string_view utf8) { record("text " + std::string{utf8}); }

Size FakeBackend::screen_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return size_;
}

Screenshot FakeBackend::capture(std::optional<Rect> region) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!region) {
        return screen_;
    }
    return screen_.region(*region);
}

void FakeBackend::set_pos(Point p) {
    std::lock_guard<std::mutex> lock(mutex_);
    pos_ = p;
}

void FakeBackend::set_screen(Screenshot shot) {
    std::lock_guard<std::mutex> lock(mutex_);
    screen_ = std::move(shot);
}

std::vector<std::string> FakeBackend::events() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return events_;
}

std::vector<std::string> FakeBackend::held_keys() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return held_;
}

void FakeBackend::record(std::string event) {
    std::lock_guard<std::mutex> lock(mutex_);
    events_.push_back(std::move(event));
}

#ifdef _WIN32
namespace {

class Win32Backend final : public Backend {
  public:
    Point mouse_pos() const override {
        POINT pt{};
        if (GetCursorPos(&pt) == 0) {
            throw Error(ErrorCode::Input, "GetCursorPos failed");
        }
        return Point{static_cast<std::int32_t>(pt.x), static_cast<std::int32_t>(pt.y)};
    }

    void move_mouse(Point p) override {
        if (SetCursorPos(p.x, p.y) == 0) {
            throw Error(ErrorCode::Input, "SetCursorPos failed");
        }
    }

    void button(MouseButton b, bool down) override {
        INPUT input{};
        input.type = INPUT_MOUSE;
        switch (b) {
        case MouseButton::Left:
            input.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            break;
        case MouseButton::Right:
            input.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            break;
        case MouseButton::Middle:
            input.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
            break;
        }
        if (SendInput(1, &input, sizeof(INPUT)) != 1) {
            throw Error(ErrorCode::Input, "SendInput(mouse button) failed");
        }
    }

    void scroll(std::int32_t dy, std::int32_t dx) override {
        if (dy != 0) {
            INPUT input{};
            input.type = INPUT_MOUSE;
            input.mi.dwFlags = MOUSEEVENTF_WHEEL;
            input.mi.mouseData = static_cast<DWORD>(dy * WHEEL_DELTA);
            if (SendInput(1, &input, sizeof(INPUT)) != 1) {
                throw Error(ErrorCode::Input, "SendInput(vertical scroll) failed");
            }
        }
        if (dx != 0) {
            INPUT input{};
            input.type = INPUT_MOUSE;
            input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
            input.mi.mouseData = static_cast<DWORD>(dx * WHEEL_DELTA);
            if (SendInput(1, &input, sizeof(INPUT)) != 1) {
                throw Error(ErrorCode::Input, "SendInput(horizontal scroll) failed");
            }
        }
    }

    void key(std::string_view name, bool down) override {
        const auto canonical = keys::normalize(name);
        if (!canonical) {
            throw Error(ErrorCode::InvalidArgument, "unknown key");
        }
        WORD vk = 0;
        if (canonical->size() == 1) {
            const SHORT mapped = VkKeyScanA((*canonical)[0]);
            if (mapped == -1) {
                throw Error(ErrorCode::InvalidArgument, "unmappable ASCII key");
            }
            vk = static_cast<WORD>(mapped & 0xFF);
        } else {
            constexpr std::array<std::pair<std::string_view, WORD>, 52> kVkTable = {{
                {"enter", VK_RETURN},
                {"tab", VK_TAB},
                {"space", VK_SPACE},
                {"backspace", VK_BACK},
                {"delete", VK_DELETE},
                {"esc", VK_ESCAPE},
                {"up", VK_UP},
                {"down", VK_DOWN},
                {"left", VK_LEFT},
                {"right", VK_RIGHT},
                {"home", VK_HOME},
                {"end", VK_END},
                {"pageup", VK_PRIOR},
                {"pagedown", VK_NEXT},
                {"insert", VK_INSERT},
                {"printscreen", VK_SNAPSHOT},
                {"pause", VK_PAUSE},
                {"capslock", VK_CAPITAL},
                {"numlock", VK_NUMLOCK},
                {"scrolllock", VK_SCROLL},
                {"shift", VK_SHIFT},
                {"shiftright", VK_RSHIFT},
                {"ctrl", VK_CONTROL},
                {"ctrlright", VK_RCONTROL},
                {"alt", VK_MENU},
                {"altright", VK_RMENU},
                {"meta", VK_LWIN},
                {"volumedown", VK_VOLUME_DOWN},
                {"volumeup", VK_VOLUME_UP},
                {"volumemute", VK_VOLUME_MUTE},
                {"f1", VK_F1},
                {"f2", VK_F2},
                {"f3", VK_F3},
                {"f4", VK_F4},
                {"f5", VK_F5},
                {"f6", VK_F6},
                {"f7", VK_F7},
                {"f8", VK_F8},
                {"f9", VK_F9},
                {"f10", VK_F10},
                {"f11", VK_F11},
                {"f12", VK_F12},
                {"f13", VK_F13},
                {"f14", VK_F14},
                {"f15", VK_F15},
                {"f16", VK_F16},
                {"f17", VK_F17},
                {"f18", VK_F18},
                {"f19", VK_F19},
                {"f20", VK_F20},
                {"f21", VK_F21},
                {"f22", VK_F22},
            }};
            const auto it = std::find_if(kVkTable.begin(), kVkTable.end(),
                                         [&](const auto& kv) { return kv.first == *canonical; });
            if (it == kVkTable.end()) {
                throw Error(ErrorCode::InvalidArgument, "unsupported Win32 virtual key");
            }
            vk = it->second;
        }
        INPUT input{};
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = vk;
        input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        if (SendInput(1, &input, sizeof(INPUT)) != 1) {
            throw Error(ErrorCode::Input, "SendInput(key) failed");
        }
    }

    void text(std::string_view utf8) override {
        if (utf8.empty()) {
            return;
        }
        const int wide_len =
            MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
        if (wide_len <= 0) {
            throw Error(ErrorCode::InvalidArgument, "invalid UTF-8 text");
        }
        std::vector<wchar_t> wide(static_cast<std::size_t>(wide_len));
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(),
                            wide_len);
        std::vector<INPUT> inputs;
        inputs.reserve(wide.size() * 2);
        for (wchar_t ch : wide) {
            INPUT down{};
            down.type = INPUT_KEYBOARD;
            down.ki.wScan = static_cast<WORD>(ch);
            down.ki.dwFlags = KEYEVENTF_UNICODE;
            INPUT up = down;
            up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            inputs.push_back(down);
            inputs.push_back(up);
        }
        if (SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT)) !=
            inputs.size()) {
            throw Error(ErrorCode::Input, "SendInput(unicode text) failed");
        }
    }

    Size screen_size() const override {
        return Size{static_cast<std::int32_t>(GetSystemMetrics(SM_CXSCREEN)),
                    static_cast<std::int32_t>(GetSystemMetrics(SM_CYSCREEN))};
    }

    Screenshot capture(std::optional<Rect> region) const override {
        const Size full = screen_size();
        const Rect area = region.value_or(Rect{0, 0, full.width, full.height});
        if (area.width <= 0 || area.height <= 0) {
            throw Error(ErrorCode::InvalidArgument, "capture region must be positive");
        }
        struct DcGuard {
            HDC dc{nullptr};
            ~DcGuard() noexcept {
                if (dc != nullptr) {
                    ReleaseDC(nullptr, dc);
                }
            }
        } screen_dc{GetDC(nullptr)};
        if (screen_dc.dc == nullptr) {
            throw Error(ErrorCode::Screenshot, "GetDC failed");
        }
        struct MemDcGuard {
            HDC dc{nullptr};
            ~MemDcGuard() noexcept {
                if (dc != nullptr) {
                    DeleteDC(dc);
                }
            }
        } mem_dc{CreateCompatibleDC(screen_dc.dc)};
        struct BitmapGuard {
            HBITMAP bmp{nullptr};
            ~BitmapGuard() noexcept {
                if (bmp != nullptr) {
                    DeleteObject(bmp);
                }
            }
        } bitmap{CreateCompatibleBitmap(screen_dc.dc, area.width, area.height)};
        if (mem_dc.dc == nullptr || bitmap.bmp == nullptr) {
            throw Error(ErrorCode::Screenshot, "GDI bitmap creation failed");
        }
        const HGDIOBJ prev = SelectObject(mem_dc.dc, bitmap.bmp);
        const BOOL ok = BitBlt(mem_dc.dc, 0, 0, area.width, area.height, screen_dc.dc, area.left,
                               area.top, SRCCOPY | CAPTUREBLT);
        SelectObject(mem_dc.dc, prev);
        if (ok == 0) {
            throw Error(ErrorCode::Screenshot, "BitBlt capture failed");
        }
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = area.width;
        bmi.bmiHeader.biHeight = -area.height; // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        std::vector<std::uint8_t> bgra(static_cast<std::size_t>(area.width) *
                                       static_cast<std::size_t>(area.height) * 4U);
        if (GetDIBits(mem_dc.dc, bitmap.bmp, 0, static_cast<UINT>(area.height), bgra.data(), &bmi,
                      DIB_RGB_COLORS) == 0) {
            throw Error(ErrorCode::Screenshot, "GetDIBits failed");
        }
        // In-place BGRA -> RGB conversion (zero second frame-sized allocation).
        const std::size_t count = bgra.size() / 4U;
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint8_t b = bgra[i * 4U];
            const std::uint8_t g = bgra[i * 4U + 1U];
            const std::uint8_t r = bgra[i * 4U + 2U];
            bgra[i * 3U] = r;
            bgra[i * 3U + 1U] = g;
            bgra[i * 3U + 2U] = b;
        }
        bgra.resize(count * 3U);
        return Screenshot(static_cast<std::uint32_t>(area.width),
                          static_cast<std::uint32_t>(area.height), std::move(bgra));
    }
};

} // namespace
#endif

std::unique_ptr<Backend> make_default_backend() {
#ifdef _WIN32
    return std::make_unique<Win32Backend>();
#else
    return std::make_unique<FakeBackend>(1920, 1080);
#endif
}

} // namespace autogui
