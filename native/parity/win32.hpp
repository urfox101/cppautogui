#pragma once
// Win32 helpers shared by the tool modules: UTF-16 conversion, OS error
// text, owned handles and the input desktop name.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "util.hpp"

#include <autogui/error.hpp>

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

namespace cppautogui::native::parity::win32 {

// UTF-16 to UTF-8; unpaired surrogates become U+FFFD (Rust from_utf16_lossy).
inline std::string utf8(std::wstring_view text) {
    const int length = static_cast<int>(text.size());
    const int size = length == 0 ? 0
                                 : WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0,
                                                       nullptr, nullptr);
    std::string out(static_cast<std::size_t>(std::max(size, 0)), '\0');
    if (size > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text.data(), length, out.data(), size, nullptr, nullptr);
    }
    return out;
}

// UTF-8 to UTF-16; empty when the conversion fails.
inline std::wstring wide(std::string_view text) {
    const int length = static_cast<int>(text.size());
    const int size =
        length == 0 ? 0 : MultiByteToWideChar(CP_UTF8, 0, text.data(), length, nullptr, 0);
    std::wstring out(static_cast<std::size_t>(std::max(size, 0)), L'\0');
    if (size > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.data(), length, out.data(), size);
    }
    return out;
}

// Rust str::trim: drops leading and trailing Unicode White_Space.
inline std::string trim(std::string_view text) {
    const std::wstring units = wide(text);
    std::size_t begin = 0;
    std::size_t end = units.size();
    while (begin < end && is_rust_space(units[begin])) {
        ++begin;
    }
    while (end > begin && is_rust_space(units[end - 1])) {
        --end;
    }
    return utf8({units.data() + begin, end - begin});
}

struct HandleCloser {
    void operator()(HANDLE handle) const noexcept {
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
        }
    }
};
// A kernel handle closed on destruction (null and INVALID_HANDLE_VALUE are not).
using Handle = std::unique_ptr<std::remove_pointer_t<HANDLE>, HandleCloser>;

struct DesktopCloser {
    void operator()(HDESK desktop) const noexcept { CloseDesktop(desktop); }
};
using Desktop = std::unique_ptr<std::remove_pointer_t<HDESK>, DesktopCloser>;

// The system text for `code` without trailing whitespace; empty when none.
inline std::string system_message(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string text = length != 0 && buffer != nullptr ? utf8({buffer, length}) : std::string();
    if (buffer != nullptr) {
        LocalFree(buffer);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\r' || text.back() == '\n' ||
                             text.back() == '\t')) {
        text.pop_back();
    }
    return text;
}

// "<message> (os error N)", the Rust io::Error display for an OS error.
inline std::string os_error_text(DWORD code) {
    const std::string message = system_message(code);
    return (message.empty() ? "Unknown error" : message) + " (os error " + std::to_string(code) +
           ")";
}

// rsautogui screensaver_windows.rs win_error, with the last error captured by
// the caller.
inline autogui::Error win_error(const std::string& operation, DWORD code) {
    if (code == ERROR_ACCESS_DENIED) {
        return autogui::Error(autogui::ErrorCode::PermissionDenied, operation);
    }
    if (code == 329) { // ERROR_OPERATION_IN_PROGRESS; older MinGW headers lack the name
        return autogui::Error(autogui::ErrorCode::Io,
                              operation +
                                  ": Windows reports a power-saving or lock transition "
                                  "(ERROR_OPERATION_IN_PROGRESS, 329)");
    }
    return autogui::Error(autogui::ErrorCode::Io, operation + ": " + os_error_text(code));
}
inline autogui::Error last_error(const std::string& operation) {
    return win_error(operation, GetLastError());
}

// Name of the input desktop (rsautogui screensaver_windows::input_desktop).
inline std::string input_desktop() {
    const Desktop desktop(OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS));
    if (!desktop) {
        throw last_error("OpenInputDesktop(read)");
    }
    std::array<wchar_t, 256> name{};
    DWORD needed = 0;
    if (!GetUserObjectInformationW(desktop.get(), UOI_NAME, name.data(),
                                   static_cast<DWORD>(sizeof(name)), &needed)) {
        throw last_error("GetUserObjectInformationW");
    }
    const auto end = std::find(name.begin(), name.end(), L'\0');
    return utf8({name.data(), static_cast<std::size_t>(end - name.begin())});
}

// Full image path of process `pid`; nullopt when it cannot be read.
inline std::optional<std::string> process_image(DWORD pid) {
    const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) {
        return std::nullopt;
    }
    std::wstring buffer(32'768, L'\0');
    auto size = static_cast<DWORD>(buffer.size());
    if (QueryFullProcessImageNameW(process.get(), 0, buffer.data(), &size) == FALSE || size == 0) {
        return std::nullopt;
    }
    return utf8({buffer.data(), size});
}

} // namespace cppautogui::native::parity::win32
