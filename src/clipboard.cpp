#include "autogui/clipboard.hpp"

#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include "autogui/error.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace autogui::clipboard {

#ifdef _WIN32
namespace {

class ClipboardGuard {
public:
    ClipboardGuard() {
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (OpenClipboard(nullptr) != 0) {
                return;
            }
            if (attempt < 4) {
                std::this_thread::sleep_for(std::chrono::milliseconds{20});
            }
        }
        throw Error(ErrorCode::Clipboard, "OpenClipboard failed");
    }
    ~ClipboardGuard() noexcept { CloseClipboard(); }

    ClipboardGuard(const ClipboardGuard&) = delete;
    ClipboardGuard& operator=(const ClipboardGuard&) = delete;
};

class GlobalLockGuard {
public:
    explicit GlobalLockGuard(HGLOBAL handle) : handle_(handle), ptr_(GlobalLock(handle)) {
        if (ptr_ == nullptr) {
            throw Error(ErrorCode::Clipboard, "GlobalLock failed");
        }
    }
    ~GlobalLockGuard() noexcept {
        if (handle_ != nullptr) {
            GlobalUnlock(handle_);
        }
    }
    [[nodiscard]] void* data() const noexcept { return ptr_; }

    GlobalLockGuard(const GlobalLockGuard&) = delete;
    GlobalLockGuard& operator=(const GlobalLockGuard&) = delete;

private:
    HGLOBAL handle_{nullptr};
    void* ptr_{nullptr};
};

}  // namespace

std::optional<std::string> get_text() {
    // Open clipboard BEFORE checking IsClipboardFormatAvailable to prevent TOCTOU race.
    ClipboardGuard guard;
    if (IsClipboardFormatAvailable(CF_UNICODETEXT) == 0) {
        return std::nullopt;
    }
    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle == nullptr) {
        throw Error(ErrorCode::Clipboard, "GetClipboardData failed");
    }
    GlobalLockGuard locked(handle);
    const auto* wide = static_cast<const wchar_t*>(locked.data());
    const std::size_t max_chars = GlobalSize(handle) / sizeof(wchar_t);
    std::size_t len = 0;
    while (len < max_chars && wide[len] != L'\0') {
        ++len;
    }
    if (len == 0) {
        return std::string{};
    }
    const int utf8_len = WideCharToMultiByte(
        CP_UTF8, 0, wide, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 0) {
        throw Error(ErrorCode::Clipboard, "WideCharToMultiByte failed");
    }
    std::string result(static_cast<std::size_t>(utf8_len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(len), result.data(), utf8_len, nullptr,
                        nullptr);
    return result;
}

void set_text(std::string_view utf8) {
    int wide_len = 0;
    if (!utf8.empty()) {
        wide_len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                       nullptr, 0);
        if (wide_len <= 0) {
            throw Error(ErrorCode::InvalidArgument, "invalid UTF-8 text");
        }
    }
    ClipboardGuard guard;
    if (EmptyClipboard() == 0) {
        throw Error(ErrorCode::Clipboard, "EmptyClipboard failed");
    }
    const std::size_t bytes = (static_cast<std::size_t>(wide_len) + 1U) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem == nullptr) {
        throw Error(ErrorCode::Clipboard, "GlobalAlloc failed");
    }
    try {
        GlobalLockGuard locked(mem);
        auto* dest = static_cast<wchar_t*>(locked.data());
        if (wide_len > 0) {
            MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), dest,
                                wide_len);
        }
        dest[wide_len] = L'\0';
    } catch (...) {
        GlobalFree(mem);
        throw;
    }
    if (SetClipboardData(CF_UNICODETEXT, mem) == nullptr) {
        GlobalFree(mem);
        throw Error(ErrorCode::Clipboard, "SetClipboardData failed");
    }
}
#else
std::optional<std::string> get_text() {
    throw Error(ErrorCode::UnsupportedPlatform, "clipboard is implemented on Windows only");
}

void set_text(std::string_view) {
    throw Error(ErrorCode::UnsupportedPlatform, "clipboard is implemented on Windows only");
}
#endif

}  // namespace autogui::clipboard
