// clipboard_read and clipboard_write: Unicode text on the Windows clipboard.
// The text is never put into an error message or a log line.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "cua_clipboard.hpp"

#include "cua_tools.hpp"
#include "errors.hpp"

#include <autogui/error.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <type_traits>

namespace cppautogui::native::parity {
namespace cua_clipboard {
namespace {

using autogui::Error;
using autogui::ErrorCode;

constexpr int kOpenAttempts = 20;
constexpr std::chrono::milliseconds kOpenRetry{25};

// Open clipboard for the lifetime of the object.
class OpenClipboardScope {
  public:
    explicit OpenClipboardScope(HWND owner) {
        for (int attempt = 0; attempt < kOpenAttempts; ++attempt) {
            if (OpenClipboard(owner)) {
                return;
            }
            std::this_thread::sleep_for(kOpenRetry);
        }
        throw Error(ErrorCode::Clipboard, "the clipboard is busy (opened by another program)");
    }
    ~OpenClipboardScope() { CloseClipboard(); }
    OpenClipboardScope(const OpenClipboardScope&) = delete;
    OpenClipboardScope& operator=(const OpenClipboardScope&) = delete;
};

// Locked global memory for the lifetime of the object.
class GlobalLockScope {
  public:
    explicit GlobalLockScope(HGLOBAL memory) : memory_(memory), data_(GlobalLock(memory)) {
        if (data_ == nullptr) {
            throw Error(ErrorCode::Clipboard, "could not lock clipboard memory");
        }
    }
    ~GlobalLockScope() { GlobalUnlock(memory_); }
    GlobalLockScope(const GlobalLockScope&) = delete;
    GlobalLockScope& operator=(const GlobalLockScope&) = delete;
    [[nodiscard]] void* data() const noexcept { return data_; }

  private:
    HGLOBAL memory_;
    void* data_;
};

struct GlobalFree_ {
    void operator()(HGLOBAL memory) const noexcept { GlobalFree(memory); }
};
// Owned until the clipboard accepts it.
using GlobalMemory = std::unique_ptr<std::remove_pointer_t<HGLOBAL>, GlobalFree_>;

struct WindowDestroy {
    void operator()(HWND window) const noexcept { DestroyWindow(window); }
};
using MessageWindow = std::unique_ptr<std::remove_pointer_t<HWND>, WindowDestroy>;

// A message-only window to own the clipboard: SetClipboardData after
// EmptyClipboard needs an owner.
MessageWindow clipboard_owner() {
    MessageWindow window{CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE,
                                        nullptr, GetModuleHandleW(nullptr), nullptr)};
    if (!window) {
        throw Error(ErrorCode::Clipboard, "could not create the clipboard owner window");
    }
    return window;
}

std::size_t utf8_prefix_bytes(std::string_view text, std::size_t chars) noexcept {
    std::size_t count = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0U) != 0x80U) {
            if (count == chars) {
                return i;
            }
            ++count;
        }
    }
    return text.size();
}

} // namespace

std::size_t count_chars(std::string_view text) noexcept {
    std::size_t count = 0;
    for (const char c : text) {
        if ((static_cast<unsigned char>(c) & 0xC0U) != 0x80U) {
            ++count;
        }
    }
    return count;
}

std::size_t validate_text(std::string_view text) {
    const std::size_t count = count_chars(text);
    if (count > kMaxClipboardChars) {
        throw Error(ErrorCode::InvalidArgument,
                    "text exceeds 100000 characters; write a shorter text");
    }
    if (text.find('\0') != std::string_view::npos) {
        throw Error(ErrorCode::InvalidArgument, "text must not contain NUL");
    }
    (void)to_utf16(text); // rejects invalid UTF-8
    return count;
}

nlohmann::json read_result(const Contents& contents) {
    using nlohmann::json;
    switch (contents.format) {
    case Contents::Format::Text: {
        const std::string& text = contents.text ? *contents.text : std::string();
        const std::size_t length = count_chars(text);
        const bool truncated = length > kMaxClipboardChars;
        return json{{"text", truncated ? text.substr(0, utf8_prefix_bytes(text, kMaxClipboardChars))
                                       : text},
                    {"format", "text"},
                    {"length", length},
                    {"truncated", truncated}};
    }
    case Contents::Format::NonText:
        return json{{"text", nullptr}, {"format", "non_text"}, {"length", 0}, {"truncated", false}};
    case Contents::Format::Empty:
        break;
    }
    return json{{"text", nullptr}, {"format", "empty"}, {"length", 0}, {"truncated", false}};
}

std::wstring to_utf16(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    if (utf8.size() > static_cast<std::size_t>(INT32_MAX)) {
        throw Error(ErrorCode::InvalidArgument, "text is too long");
    }
    const int size = static_cast<int>(utf8.size());
    const int wide = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), size, nullptr, 0);
    if (wide <= 0) {
        throw Error(ErrorCode::InvalidArgument, "text is not valid UTF-8");
    }
    std::wstring out(static_cast<std::size_t>(wide), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), size, out.data(), wide);
    return out;
}

std::string to_utf8(std::wstring_view utf16) {
    if (utf16.empty()) {
        return {};
    }
    const int size = static_cast<int>(std::min<std::size_t>(utf16.size(), INT32_MAX));
    // Unpaired surrogates become U+FFFD.
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, utf16.data(), size, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, utf16.data(), size, out.data(), bytes, nullptr, nullptr);
    return out;
}

Contents read_clipboard() {
    const OpenClipboardScope open(nullptr);
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        return Contents{CountClipboardFormats() == 0 ? Contents::Format::Empty
                                                     : Contents::Format::NonText};
    }
    const HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle == nullptr) {
        throw Error(ErrorCode::Clipboard, "could not read the clipboard text");
    }
    const GlobalLockScope lock(handle);
    const auto* chars = static_cast<const wchar_t*>(lock.data());
    const std::size_t capacity = GlobalSize(handle) / sizeof(wchar_t);
    std::size_t length = 0;
    while (length < capacity && chars[length] != L'\0') {
        ++length;
    }
    return Contents{Contents::Format::Text, to_utf8(std::wstring_view(chars, length))};
}

void write_clipboard(std::string_view utf8) {
    const std::wstring wide = to_utf16(utf8);
    const std::size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    GlobalMemory memory{GlobalAlloc(GMEM_MOVEABLE, bytes)};
    if (!memory) {
        throw Error(ErrorCode::Clipboard, "could not allocate clipboard memory");
    }
    {
        const GlobalLockScope lock(memory.get());
        std::memcpy(lock.data(), wide.c_str(), bytes);
    }
    const MessageWindow owner = clipboard_owner();
    const OpenClipboardScope open(owner.get());
    if (!EmptyClipboard()) {
        throw Error(ErrorCode::Clipboard, "could not empty the clipboard");
    }
    if (SetClipboardData(CF_UNICODETEXT, memory.get()) == nullptr) {
        throw Error(ErrorCode::Clipboard, "could not set the clipboard text");
    }
    (void)memory.release(); // owned by the clipboard now
}

} // namespace cua_clipboard

ToolResult call_cua_clipboard(Session&, const std::string& name, const json& args,
                              const Check& check_in) {
    const Check check = check_in ? check_in : Check([] {});
    if (name == "clipboard_read") {
        const Args a(args, {}, "struct Empty");
        check();
        return ToolResult{cua_clipboard::read_result(cua_clipboard::read_clipboard())};
    }
    if (name == "clipboard_write") {
        const Args a(args, {"text"}, "struct ClipboardWrite");
        const std::string text = a.string("text");
        const std::size_t length = cua_clipboard::validate_text(text);
        check();
        cua_clipboard::write_clipboard(text);
        return ToolResult{json{{"written", true}, {"length", length}}};
    }
    throw autogui::Error(autogui::ErrorCode::InvalidArgument, "unknown tool");
}

} // namespace cppautogui::native::parity
