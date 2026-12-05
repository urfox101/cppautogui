#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "action_notice.hpp"

#include <autogui/dpi.hpp>
#include <autogui/stop.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cwchar>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>

namespace cppautogui::native {
namespace {

constexpr wchar_t window_class[] = L"CppAutoGuiComputerUseNotice";
constexpr wchar_t headline[] = L"Computer use! Don't move!";
constexpr ULONGLONG linger_ms = 15'000;
constexpr DWORD stop_poll_ms = 25;
// The WinLibs SDK predates this Windows 10 2004 display affinity constant.
constexpr DWORD exclude_from_capture = 0x11;

constexpr COLORREF background = RGB(23, 55, 101);
constexpr COLORREF outline = RGB(120, 169, 230);
constexpr COLORREF headline_color = RGB(255, 255, 255);
constexpr COLORREF shortcut_color = RGB(219, 233, 255);
constexpr UINT text_flags = DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS;

const wchar_t* shortcut_text() noexcept {
    const auto* lang = _wgetenv(L"AUTOGUI_LANG");
    const bool chinese = lang && *lang
        ? _wcsnicmp(lang, L"zh", 2) == 0
        : PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE;
    return chinese ? L"按 Ctrl+Alt+F12 緊急停止" : L"Ctrl+Alt+F12 = emergency stop";
}

struct DeleteGdiObject {
    void operator()(HGDIOBJ handle) const noexcept { DeleteObject(handle); }
};

struct CloseWinHandle {
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};

using Font = std::unique_ptr<std::remove_pointer_t<HFONT>, DeleteGdiObject>;
using Event = std::unique_ptr<std::remove_pointer_t<HANDLE>, CloseWinHandle>;

// All Win32 window and GDI operations are confined to their owning UI thread.
class NoticeWindow {
  public:
    NoticeWindow() noexcept = default;
    NoticeWindow(const NoticeWindow&) = delete;
    NoticeWindow& operator=(const NoticeWindow&) = delete;

    ~NoticeWindow() {
        if (hwnd_) DestroyWindow(hwnd_);
    }

    bool create() noexcept {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSW registration{};
        registration.lpfnWndProc = window_proc;
        registration.hInstance = instance;
        registration.lpszClassName = window_class;
        if (!RegisterClassW(&registration) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
        hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
                                    WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                window_class, L"", WS_POPUP, 0, 0, 1, 1, nullptr,
                                nullptr, instance, this);
        if (!hwnd_ || !SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA)) {
            return false;
        }

        // Older systems can accept the request but provide only WDA_MONITOR.
        // In that mode a covered capture patch can still change, so stay hidden.
        DWORD affinity{};
        return SetWindowDisplayAffinity(hwnd_, exclude_from_capture) &&
            GetWindowDisplayAffinity(hwnd_, &affinity) && affinity == exclude_from_capture;
    }

    bool refresh(bool visible) noexcept {
        if (!visible) {
            if (IsWindowVisible(hwnd_)) ShowWindow(hwnd_, SW_HIDE);
            return false;
        }
        if (layout_dirty_ && !layout()) {
            if (IsWindowVisible(hwnd_)) ShowWindow(hwnd_, SW_HIDE);
            return false;
        }
        if (!IsWindowVisible(hwnd_)) {
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            UpdateWindow(hwnd_);
        }
        return IsWindowVisible(hwnd_) != FALSE;
    }

  private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam,
                                        LPARAM lparam) noexcept {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* self = reinterpret_cast<NoticeWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (message) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_CLOSE:
            return 0; // The session owns window lifetime.
        case WM_DPICHANGED:
        case WM_SETTINGCHANGE:
        case WM_DISPLAYCHANGE:
            if (self) self->layout_dirty_ = true;
            break;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            const HDC dc = BeginPaint(hwnd, &paint);
            if (self && dc) self->paint(dc);
            EndPaint(hwnd, &paint);
            return 0;
        }
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    static Font font(int height, int weight) noexcept {
        return Font(CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI"));
    }

    static SIZE text_extent(HDC dc, HFONT font_handle, const wchar_t* text) noexcept {
        const auto old = SelectObject(dc, font_handle);
        SIZE size{};
        GetTextExtentPoint32W(dc, text, static_cast<int>(std::wcslen(text)), &size);
        SelectObject(dc, old);
        return size;
    }

    bool layout() noexcept {
        RECT work{};
        if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) return false;
        static const auto dpi_for_window = std::bit_cast<decltype(&GetDpiForWindow)>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
        const UINT current_dpi = dpi_for_window ? dpi_for_window(hwnd_) : 96U;
        const auto px = [dpi = current_dpi ? current_dpi : 96U](int dip) {
            return MulDiv(dip, static_cast<int>(dpi), 96);
        };

        auto title_font = font(px(20), FW_SEMIBOLD);
        auto shortcut_font = font(px(14), FW_NORMAL);
        if (!title_font || !shortcut_font) return false;
        const HDC dc = GetDC(hwnd_);
        if (!dc) return false;
        const SIZE title = text_extent(dc, title_font.get(), headline);
        const SIZE shortcut = text_extent(dc, shortcut_font.get(), shortcut_);
        ReleaseDC(hwnd_, dc);
        if (title.cx <= 0 || shortcut.cx <= 0) return false;

        const int margin = px(14);
        const int pad_x = px(16);
        const int pad_y = px(8);
        const int width = std::min(static_cast<int>(std::max(title.cx, shortcut.cx)) + pad_x * 2,
                                   static_cast<int>(work.right - work.left) - margin * 2);
        const int height = static_cast<int>(title.cy + shortcut.cy) + pad_y * 2 + px(2);
        if (width <= pad_x * 2 || height + margin > work.bottom - work.top) return false;
        const int left = work.left + (work.right - work.left - width) / 2;
        radius_ = px(14);
        title_font_.swap(title_font);
        shortcut_font_.swap(shortcut_font);
        title_rect_ = {pad_x, pad_y, width - pad_x, pad_y + title.cy};
        const LONG shortcut_top = title_rect_.bottom + px(2);
        shortcut_rect_ = {pad_x, shortcut_top, width - pad_x, shortcut_top + shortcut.cy};

        layout_dirty_ = false; // A DPI change during placement can mark it dirty again.
        if (!SetWindowPos(hwnd_, HWND_TOPMOST, left, work.top + margin, width, height,
                          SWP_NOACTIVATE)) {
            layout_dirty_ = true;
            return false;
        }
        const HRGN shape = CreateRoundRectRgn(0, 0, width + 1, height + 1, radius_, radius_);
        if (shape && !SetWindowRgn(hwnd_, shape, TRUE)) DeleteObject(shape);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }

    void paint(HDC dc) const noexcept {
        RECT client{};
        GetClientRect(hwnd_, &client);
        const int saved = SaveDC(dc);
        if (!saved) return;

        SelectObject(dc, GetStockObject(DC_BRUSH));
        SelectObject(dc, GetStockObject(DC_PEN));
        SetDCBrushColor(dc, background);
        SetDCPenColor(dc, outline);
        RoundRect(dc, 0, 0, client.right, client.bottom, radius_, radius_);
        SetBkMode(dc, TRANSPARENT);
        if (title_font_ && shortcut_font_) {
            RECT title_rect = title_rect_;
            SelectObject(dc, title_font_.get());
            SetTextColor(dc, headline_color);
            DrawTextW(dc, headline, -1, &title_rect, text_flags);
            RECT shortcut_rect = shortcut_rect_;
            SelectObject(dc, shortcut_font_.get());
            SetTextColor(dc, shortcut_color);
            DrawTextW(dc, shortcut_, -1, &shortcut_rect, text_flags);
        }
        RestoreDC(dc, saved);
    }

    HWND hwnd_{};
    const wchar_t* shortcut_ = shortcut_text();
    Font title_font_;
    Font shortcut_font_;
    RECT title_rect_{};
    RECT shortcut_rect_{};
    int radius_{};
    bool layout_dirty_{true};
};

} // namespace

class ActionNotice::Worker {
  public:
    explicit Worker(const autogui::stop::StopLatch& stop) : stop_(stop) {
        if (!wake_) throw std::runtime_error("Could not create the action notice event");
        thread_ = std::jthread([this](std::stop_token shutdown) { run(shutdown); });
    }

    ~Worker() {
        thread_.request_stop();
        SetEvent(wake_.get());
        // jthread joins before the wake event is closed.
    }

    void begin(bool enabled) noexcept {
        enabled_ = enabled;
        if (enabled) ++active_;
        refresh_deadline();
    }

    void end() noexcept {
        --active_;
        refresh_deadline();
    }

  private:
    void refresh_deadline() noexcept {
        ULONGLONG deadline{};
        if (enabled_) {
            deadline = active_ ? std::numeric_limits<ULONGLONG>::max() : GetTickCount64() + linger_ms;
        }
        deadline_.store(deadline, std::memory_order_release);
        SetEvent(wake_.get());
    }

    void run(std::stop_token shutdown) {
        const autogui::DpiGuard dpi;
        NoticeWindow window;
        if (shutdown.stop_requested() || !window.create()) return;
        const HANDLE event = wake_.get();
        while (!shutdown.stop_requested()) {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message == WM_QUIT) return;
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            const bool wanted = !stop_.tripped() &&
                deadline_.load(std::memory_order_acquire) > GetTickCount64();
            const bool visible = window.refresh(wanted);
            if (MsgWaitForMultipleObjectsEx(1, &event, visible ? stop_poll_ms : INFINITE,
                                            QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED) {
                return;
            }
        }
    }

    const autogui::stop::StopLatch& stop_;
    Event wake_{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    std::atomic<ULONGLONG> deadline_{};
    std::size_t active_{};
    bool enabled_{};
    std::jthread thread_;
};

ActionNotice::Activity::~Activity() {
    if (worker_) worker_->end();
}

ActionNotice::ActionNotice(const autogui::stop::StopLatch& stop) noexcept : stop_(stop) {}
ActionNotice::~ActionNotice() = default;

ActionNotice::Activity ActionNotice::begin(bool enabled) noexcept {
    enabled = enabled && !stop_.tripped();
    if (enabled && !attempted_) {
        attempted_ = true;
        try {
            worker_ = std::make_unique<Worker>(stop_);
        } catch (...) {
            return Activity(nullptr); // The notice is optional on headless or restricted desktops.
        }
    }
    if (worker_) worker_->begin(enabled);
    return Activity(enabled ? worker_.get() : nullptr);
}

bool is_action_notice_window(std::uintptr_t window) noexcept {
    if (!window) return false;
    const HWND hwnd = reinterpret_cast<HWND>(window);
    wchar_t name[sizeof(window_class) / sizeof(*window_class) + 1]{};
    return GetClassNameW(hwnd, name, static_cast<int>(sizeof(name) / sizeof(*name))) != 0 &&
        std::wcscmp(name, window_class) == 0;
}

} // namespace cppautogui::native
