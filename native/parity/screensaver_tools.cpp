// Port of rsautogui crates/control/src/mcp/screensaver.rs,
// commands/screensaver.rs and commands/screensaver_windows.rs (commit
// 3e52013). See screensaver_tools.hpp for the managed pause design.
#include "screensaver_tools.hpp"

#include "errors.hpp"

#include <autogui/error.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h first.
#include <ntsecapi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace cppautogui::native::parity {
namespace screensaver {
namespace {

using autogui::Error;
using autogui::ErrorCode;
using nlohmann::json;
using namespace std::chrono_literals;

// ---- small helpers ---------------------------------------------------------

std::string narrow(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(std::max(size, 0)), '\0');
    if (size > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(),
                            size, nullptr, nullptr);
    }
    return out;
}

std::wstring widen(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
    std::wstring out(static_cast<std::size_t>(std::max(size, 0)), L'\0');
    if (size > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(),
                            size);
    }
    return out;
}

std::string path_text(const std::filesystem::path& path) { return narrow(path.native()); }

std::string trim(std::string_view text) {
    const auto space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    while (!text.empty() && space(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && space(text.back())) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

std::string bool_text(bool value) { return value ? "true" : "false"; }

// Rust io::Error Display of an OS error: "<system message> (os error N)".
std::string os_error(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string message;
    if (length != 0 && buffer != nullptr) {
        message = trim(narrow(std::wstring_view(buffer, length)));
    }
    if (buffer != nullptr) {
        LocalFree(buffer);
    }
    if (message.empty()) {
        message = "Unknown error";
    }
    return message + " (os error " + std::to_string(code) + ")";
}

Error io_error(DWORD code) { return Error(ErrorCode::Io, os_error(code)); }

// winerror.h value; older MinGW headers lack the name.
constexpr DWORD error_operation_in_progress = 329;

// screensaver_windows.rs win_error, with the last error captured by the caller.
Error win_error(const std::string& operation, DWORD code) {
    if (code == ERROR_ACCESS_DENIED) {
        return Error(ErrorCode::PermissionDenied, operation);
    }
    if (code == error_operation_in_progress) {
        return Error(ErrorCode::Io,
                     operation +
                         ": Windows reports a power-saving or lock transition "
                         "(ERROR_OPERATION_IN_PROGRESS, " +
                         std::to_string(code) + ")");
    }
    return Error(ErrorCode::Io, operation + ": " + os_error(code));
}
Error last_error(const std::string& operation) { return win_error(operation, GetLastError()); }

// ---- the durable context (Context in screensaver_windows.rs) ---------------

struct Context {
    Platform& platform;
    std::string logon;
    std::filesystem::path journal;

    static Context open(Platform& platform) {
        auto logon = platform.logon();
        auto journal = platform.local_app_data() / L"autogui" /
                       widen("screensaver-pause-" + logon + ".state");
        return Context{platform, std::move(logon), std::move(journal)};
    }

    [[nodiscard]] std::optional<Record> record() const {
        const HANDLE raw = CreateFileW(journal.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (raw == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
                return std::nullopt;
            }
            throw io_error(code);
        }
        const std::unique_ptr<void, decltype(&CloseHandle)> file(raw, &CloseHandle);
        std::string content;
        std::array<char, 513> buffer{};
        DWORD total = 0;
        while (total < buffer.size()) {
            DWORD read = 0;
            if (!ReadFile(raw, buffer.data() + total, static_cast<DWORD>(buffer.size()) - total,
                          &read, nullptr)) {
                throw io_error(GetLastError());
            }
            if (read == 0) {
                break;
            }
            total += read;
        }
        if (total > 512) {
            throw Error(ErrorCode::InvalidArgument, "screensaver recovery record is too large");
        }
        return Record::decode(std::string(buffer.data(), total), logon);
    }

    void save(const Record& value) const {
        std::error_code ec;
        std::filesystem::create_directories(journal.parent_path(), ec);
        if (ec) {
            throw io_error(static_cast<DWORD>(ec.value()));
        }
        // An interrupted write is kept for diagnosis; settings have not yet
        // been touched. Never replace a pre-existing recovery record.
        const HANDLE raw = CreateFileW(journal.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
        if (raw == INVALID_HANDLE_VALUE) {
            throw io_error(GetLastError());
        }
        const std::unique_ptr<void, decltype(&CloseHandle)> file(raw, &CloseHandle);
        const auto bytes = value.encode(logon);
        DWORD written = 0;
        if (!WriteFile(raw, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) ||
            written != bytes.size()) {
            throw io_error(GetLastError());
        }
        if (!FlushFileBuffers(raw)) {
            throw io_error(GetLastError());
        }
    }

    void set_enabled(bool enabled) const {
        platform.set_active(enabled);
        if ((platform.setting(Setting::Active) != 0) != enabled) {
            throw Error(ErrorCode::PermissionDenied,
                        "Windows did not retain the requested screensaver state");
        }
    }

    // True when a record existed (and was applied and removed).
    bool restore() const {
        const auto value = record();
        if (!value) {
            return false;
        }
        if (needs_restore(*value, platform.setting(Setting::Active) != 0)) {
            set_enabled(true);
        }
        // Only remove the journal after readback/restoration has succeeded.
        if (!DeleteFileW(journal.c_str())) {
            throw io_error(GetLastError());
        }
        return true;
    }
};

void println(std::string& out, const std::string& line) {
    out += line;
    out += '\n';
}

void print_desktop(Platform& platform, std::string& out) {
    const bool z = zh();
    try {
        println(out, text::desktop(z, platform.input_desktop()));
    } catch (const Error& e) {
        println(out, text::desktop(z, std::nullopt, error_message(e)));
    } catch (const std::exception& e) {
        println(out, text::desktop(z, std::nullopt, e.what()));
    }
    println(out, text::cursor(z, platform.cursor_error()));
}

// cli/errors.rs runtime races.
constexpr std::array<std::string_view, 4> race_messages{
    "multiple windows match; supply a more specific title",
    "multiple image matches; use a more distinctive template",
    "target window moved; retry recognition",
    "target or cursor moved before click; retry recognition",
};

std::optional<std::string> cli_hint(const Error& error, bool z) {
    const auto pick = [z](const char* en, const char* zhs) { return std::string(z ? zhs : en); };
    const std::string message = error.what();
    switch (error.code()) {
    case ErrorCode::WindowNotFound:
        return pick("Run 'cppautogui-control list' to see window titles.",
                    "請執行 cppautogui-control list 查看視窗標題。");
    case ErrorCode::ImageNotFound:
        return pick("Check the template, confidence and that the window is visible; use "
                    "'capture' to compare.",
                    "請確認範本圖片、相似度，以及視窗是否可見；可用 capture 比對。");
    case ErrorCode::FailSafe:
        return pick("The cursor reached a primary-monitor corner; input was aborted on purpose.",
                    "游標到了主螢幕角落，已刻意中止輸入。");
    case ErrorCode::PermissionDenied:
    case ErrorCode::UnsupportedPlatform:
    case ErrorCode::FeatureDisabled:
        return pick("Run 'cppautogui-control doctor' to check the environment.",
                    "請執行 cppautogui-control doctor 檢查環境。");
    case ErrorCode::InvalidArgument:
        if (message == race_messages[0]) {
            return pick("Use a more specific title or --process; 'cppautogui-control list' shows "
                        "the candidates.",
                        "請使用更明確的標題或 --process；cppautogui-control list 可列出候選視窗。");
        }
        if (message == race_messages[1]) {
            return pick("Crop a more distinctive template or raise the confidence.",
                        "請裁切更有辨識度的範本，或提高相似度。");
        }
        if (std::find(race_messages.begin(), race_messages.end(), message) !=
            race_messages.end()) {
            return pick("The window changed while running; keep it still and retry.",
                        "視窗在執行時發生變化；請保持視窗不動後重試。");
        }
        return pick("Run 'cppautogui-control --help' (or '<command> --help').",
                    "請執行 cppautogui-control --help（或 <命令> --help）。");
    default:
        return std::nullopt;
    }
}

// ---- the real Win32 platform ------------------------------------------------

struct OwnedHandle {
    HANDLE handle{nullptr};
    OwnedHandle() = default;
    explicit OwnedHandle(HANDLE h) : handle(h) {}
    OwnedHandle(const OwnedHandle&) = delete;
    OwnedHandle& operator=(const OwnedHandle&) = delete;
    ~OwnedHandle() { reset(); }
    void reset() noexcept {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
        }
        handle = nullptr;
    }
};

struct OwnedDesktop {
    HDESK desktop{nullptr};
    explicit OwnedDesktop(HDESK d) : desktop(d) {}
    OwnedDesktop(const OwnedDesktop&) = delete;
    OwnedDesktop& operator=(const OwnedDesktop&) = delete;
    ~OwnedDesktop() {
        if (desktop != nullptr) {
            CloseDesktop(desktop);
        }
    }
};

class MutexLock final : public Platform::Handle {
  public:
    explicit MutexLock(HANDLE mutex) : mutex_(mutex) {}
    ~MutexLock() override { ReleaseMutex(mutex_.handle); } // then CloseHandle

  private:
    OwnedHandle mutex_;
};

class EventSignal final : public Platform::Signal {
  public:
    explicit EventSignal(HANDLE event) : event_(event) {}
    void set() override {
        if (!SetEvent(event_.handle)) {
            throw last_error("SetEvent");
        }
    }
    bool wait(std::chrono::milliseconds wait) override {
        switch (WaitForSingleObject(event_.handle, static_cast<DWORD>(wait.count()))) {
        case WAIT_OBJECT_0:
            return true;
        case WAIT_TIMEOUT:
            return false;
        default:
            throw last_error("WaitForSingleObject(screensaver resume)");
        }
    }

  private:
    OwnedHandle event_;
};

class DisplayAwake final : public Platform::Handle {
  public:
    explicit DisplayAwake(EXECUTION_STATE previous) : previous_(previous) {}
    ~DisplayAwake() override { SetThreadExecutionState(previous_ | ES_CONTINUOUS); }

  private:
    EXECUTION_STATE previous_;
};

BOOL CALLBACK collect_windows(HWND hwnd, LPARAM data) {
    reinterpret_cast<std::vector<HWND>*>(data)->push_back(hwnd);
    return TRUE;
}

// The process owning `hwnd` when its image is a .scr; throws identity errors.
std::optional<DWORD> saver_process(HWND hwnd) {
    DWORD pid = 0;
    if (GetWindowThreadProcessId(hwnd, &pid) == 0) {
        return std::nullopt;
    }
    const OwnedHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (process.handle == nullptr) {
        throw last_error("OpenProcess(screen saver identity)");
    }
    std::wstring image(32'768, L'\0');
    DWORD length = static_cast<DWORD>(image.size());
    if (!QueryFullProcessImageNameW(process.handle, 0, image.data(), &length)) {
        throw last_error("QueryFullProcessImageNameW");
    }
    image.resize(length);
    std::string name = narrow(image);
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (name.size() < 4 || name.compare(name.size() - 4, 4, ".scr") != 0) {
        return std::nullopt;
    }
    return pid;
}

class WindowsPlatform final : public Platform {
  public:
    std::int32_t setting(Setting which) override {
        UINT action = SPI_GETSCREENSAVEACTIVE;
        switch (which) {
        case Setting::Active:
            action = SPI_GETSCREENSAVEACTIVE;
            break;
        case Setting::Running:
            action = SPI_GETSCREENSAVERRUNNING;
            break;
        case Setting::Timeout:
            action = SPI_GETSCREENSAVETIMEOUT;
            break;
        case Setting::Secure:
            action = SPI_GETSCREENSAVESECURE;
            break;
        }
        INT value = 0;
        if (!SystemParametersInfoW(action, 0, &value, 0)) {
            throw last_error("SystemParametersInfoW(read screensaver)");
        }
        return value;
    }

    void set_active(bool enabled) override {
        // fWinIni=0 changes only the current session value. It does not
        // update the user's profile, password requirement, timeout or lock.
        if (!SystemParametersInfoW(SPI_SETSCREENSAVEACTIVE, enabled ? 1U : 0U, nullptr, 0)) {
            throw last_error("cannot change screensaver state; unlock Windows or check policy");
        }
    }

    std::string logon() override {
        HANDLE raw = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) {
            throw last_error("OpenProcessToken");
        }
        const OwnedHandle token(raw);
        TOKEN_STATISTICS statistics{};
        DWORD length = 0;
        if (!GetTokenInformation(token.handle, TokenStatistics, &statistics, sizeof(statistics),
                                 &length)) {
            throw last_error("GetTokenInformation");
        }
        // LUIDs can be reused after reboot; the logon time keeps an old
        // recovery record from being applied to a later Windows logon.
        PSECURITY_LOGON_SESSION_DATA session = nullptr;
        const NTSTATUS status = LsaGetLogonSessionData(&statistics.AuthenticationId, &session);
        if (status != 0) {
            throw io_error(LsaNtStatusToWinError(status));
        }
        if (session == nullptr) {
            throw Error(ErrorCode::PermissionDenied,
                        "screensaver controls require an interactive user logon");
        }
        const auto logon_time = session->LogonTime.QuadPart;
        LsaFreeReturnBuffer(session);
        if (logon_time <= 0) {
            throw Error(ErrorCode::PermissionDenied,
                        "screensaver controls require a user logon timestamp");
        }
        std::array<char, 64> id{};
        std::snprintf(id.data(), id.size(), "%08x%08x-%016llx",
                      static_cast<unsigned>(statistics.AuthenticationId.HighPart),
                      static_cast<unsigned>(statistics.AuthenticationId.LowPart),
                      static_cast<unsigned long long>(logon_time));
        return id.data();
    }

    std::filesystem::path local_app_data() override {
        const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
        if (local == nullptr) {
            throw Error(ErrorCode::InvalidArgument, "LOCALAPPDATA is unavailable");
        }
        return std::filesystem::path(local);
    }

    std::unique_ptr<Handle> lock(const std::string& logon,
                                 std::chrono::milliseconds wait) override {
        const auto name = widen("Local\\AutoGui.ScreenSaver." + logon + ".Mutex");
        const HANDLE raw = CreateMutexW(nullptr, FALSE, name.c_str());
        if (raw == nullptr) {
            throw last_error("CreateMutexW");
        }
        OwnedHandle mutex(raw);
        switch (WaitForSingleObject(raw, static_cast<DWORD>(wait.count()))) {
        case WAIT_OBJECT_0:
        case WAIT_ABANDONED:
            mutex.handle = nullptr;
            return std::make_unique<MutexLock>(raw);
        case WAIT_TIMEOUT:
            return nullptr;
        default:
            throw last_error("WaitForSingleObject(screensaver mutex)");
        }
    }

    std::unique_ptr<Signal> resume_signal(const std::string& logon) override {
        // Consume a resume signal when the sole pause owner observes it. Do
        // not reset at startup: that would discard a concurrent resume.
        const auto name = widen("Local\\AutoGui.ScreenSaver." + logon + ".Resume");
        const HANDLE raw = CreateEventW(nullptr, FALSE, FALSE, name.c_str());
        if (raw == nullptr) {
            throw last_error("CreateEventW");
        }
        return std::make_unique<EventSignal>(raw);
    }

    std::unique_ptr<Handle> keep_display_awake() override {
        // Holds the display awake only; screensaver suppression still needs
        // SPI_SETSCREENSAVEACTIVE, and neither unlocks Windows.
        const EXECUTION_STATE previous =
            SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
        if (previous == 0) {
            throw last_error("SetThreadExecutionState(display awake)");
        }
        return std::make_unique<DisplayAwake>(previous);
    }

    std::string input_desktop() override {
        const HDESK raw = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        if (raw == nullptr) {
            throw last_error("OpenInputDesktop(read)");
        }
        const OwnedDesktop desktop(raw);
        std::array<wchar_t, 256> name{};
        DWORD needed = 0;
        if (!GetUserObjectInformationW(raw, UOI_NAME, name.data(),
                                       static_cast<DWORD>(sizeof(name)), &needed)) {
            throw last_error("GetUserObjectInformationW");
        }
        const auto end = std::find(name.begin(), name.end(), L'\0');
        return narrow(std::wstring_view(name.data(), static_cast<std::size_t>(end - name.begin())));
    }

    std::optional<std::uint32_t> cursor_error() override {
        POINT point{};
        if (!GetCursorPos(&point)) {
            return static_cast<std::uint32_t>(GetLastError());
        }
        return std::nullopt;
    }

    CloseResult close_saver_windows() override {
        const HDESK raw = OpenDesktopW(L"Screen-saver", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
        if (raw == nullptr) {
            throw last_error("cannot access Screen-saver desktop; unlock Windows or dismiss the "
                             "screen saver manually");
        }
        const OwnedDesktop desktop(raw);
        std::vector<HWND> windows;
        if (!EnumDesktopWindows(raw, &collect_windows, reinterpret_cast<LPARAM>(&windows))) {
            throw last_error("EnumDesktopWindows(Screen-saver)");
        }
        CloseResult result;
        for (const HWND hwnd : windows) {
            std::optional<DWORD> pid;
            try {
                pid = saver_process(hwnd);
            } catch (const Error&) {
                result.identity_error = std::current_exception();
                continue;
            }
            if (!pid) {
                continue;
            }
            DWORD current = 0;
            if (GetWindowThreadProcessId(hwnd, &current) == 0 || current != *pid) {
                continue;
            }
            // Only .scr windows on the dedicated saver desktop. Never close
            // default-desktop applications or kill a process.
            if (!PostMessageW(hwnd, WM_CLOSE, 0, 0)) {
                throw last_error("PostMessageW(screen saver WM_CLOSE)");
            }
            ++result.posted;
        }
        return result;
    }

    std::chrono::steady_clock::time_point now() override { return std::chrono::steady_clock::now(); }
    void sleep(std::chrono::milliseconds duration) override {
        std::this_thread::sleep_for(duration);
    }
};

// serde visitor for a deny_unknown_fields struct (sorted keys).
template <class F>
void visit_struct(const json& value, std::initializer_list<std::string_view> fields,
                  std::string_view type, F&& on_field) {
    if (!value.is_object()) {
        [[maybe_unused]] const Args reject(value, fields, type);
    }
    for (const auto& [key, field] : value.items()) {
        if (std::find(fields.begin(), fields.end(), key) == fields.end()) {
            [[maybe_unused]] const Args reject(value, fields, type);
        }
        on_field(key, field);
    }
}

} // namespace

// ---- commands/screensaver.rs ------------------------------------------------

ParsedCommand parse_command(const std::vector<std::string>& args) {
    const auto invalid = [] {
        return Error(ErrorCode::InvalidArgument,
                     "use screensaver status|pause [1..86400 seconds]|resume|stop");
    };
    if (args.empty()) {
        return {Command::Status, 0};
    }
    const auto& first = args.front();
    if (first == "status" && args.size() == 1) {
        return {Command::Status, 0};
    }
    if (first == "resume" && args.size() == 1) {
        return {Command::Resume, 0};
    }
    if (first == "stop" && args.size() == 1) {
        return {Command::Stop, 0};
    }
    if (first == "pause" && (args.size() <= 2 || (args.size() == 3 && args[2] == "--managed"))) {
        std::uint64_t seconds = 900;
        if (args.size() >= 2) {
            // Rust u64::from_str: ASCII digits with an optional leading '+'.
            std::string_view digits = args[1];
            if (!digits.empty() && digits.front() == '+') {
                digits.remove_prefix(1);
            }
            if (digits.empty() || digits.size() > 20 ||
                !std::all_of(digits.begin(), digits.end(),
                             [](char c) { return c >= '0' && c <= '9'; })) {
                throw invalid();
            }
            try {
                seconds = std::stoull(std::string(digits));
            } catch (const std::out_of_range&) {
                throw invalid();
            }
        }
        if (seconds < 1 || seconds > 86'400) {
            throw invalid();
        }
        return {args.size() == 3 ? Command::ManagedPause : Command::Pause, seconds};
    }
    throw invalid();
}

std::string Record::encode(const std::string& logon) const {
    return "autogui-screensaver-v1\n" + logon + "\n" + (original_enabled ? "1" : "0") + "\n";
}

Record Record::decode(const std::string& text, const std::string& logon) {
    // Rust str::lines: split on '\n', strip one trailing '\r', no final
    // empty line.
    std::vector<std::string_view> fields;
    std::string_view rest = text;
    while (!rest.empty()) {
        const auto end = rest.find('\n');
        auto line = rest.substr(0, end);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        fields.push_back(line);
        if (end == std::string_view::npos) {
            break;
        }
        rest.remove_prefix(end + 1);
    }
    if (fields.size() != 3 || fields[0] != "autogui-screensaver-v1" || fields[1] != logon) {
        throw Error(ErrorCode::InvalidArgument,
                    "invalid screensaver recovery record; preserve it for manual recovery");
    }
    if (fields[2] == "0") {
        return Record{false};
    }
    if (fields[2] == "1") {
        return Record{true};
    }
    throw Error(ErrorCode::InvalidArgument, "invalid screensaver enabled state in recovery record");
}

bool needs_restore(const Record& record, bool currently_enabled) noexcept {
    return record.original_enabled && !currently_enabled;
}

bool zh() {
    const char* value = std::getenv("AUTOGUI_LANG");
    if (value == nullptr) {
        return false;
    }
    std::string lower(value);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower.rfind("zh", 0) == 0;
}

namespace text {
namespace {
std::string t(bool zh, std::string en, std::string zhs) { return zh ? std::move(zhs) : std::move(en); }
} // namespace

std::string restore_failed(bool zh, const std::string& error, const std::string& journal) {
    return t(zh,
             "Restore failed: " + error + "; unlock, then run screensaver resume. Record: " +
                 journal,
             "還原失敗：" + error + "；請解除鎖定後執行 screensaver resume。紀錄：" + journal);
}
std::vector<std::string> pause_started(bool zh, std::uint64_t seconds, bool enabled,
                                       const std::string& journal) {
    const auto s = std::to_string(seconds);
    return {
        t(zh,
          "Screen saver auto-start paused; restores in " + s +
              " s. Press Ctrl+C, or run screensaver resume elsewhere, to restore early.",
          "已暫停螢幕保護程式自動啟動，" + s +
              " 秒後還原；Ctrl+C 或另開終端執行 screensaver resume 可提早還原。"),
        t(zh, "Originally enabled: " + bool_text(enabled) + "; recovery record: " + journal,
          "原本啟用：" + bool_text(enabled) + "；還原紀錄：" + journal),
    };
}
std::string pause_finished(bool zh) {
    return t(zh, "Pause finished; original settings restored.", "暫停已結束，已完成原設定還原。");
}
std::string restored_from_record(bool zh) {
    return t(zh, "Original settings restored from the pause record.", "已依暫停紀錄還原原設定。");
}
std::string nothing_to_restore(bool zh) {
    return t(zh, "No pending pause record; any running pause has ended.",
             "目前沒有待還原的暫停紀錄；執行中的暫停已結束。");
}
std::string enabled(bool zh, bool value) {
    return t(zh, "Screen saver enabled: " + bool_text(value), "螢幕保護程式啟用：" + bool_text(value));
}
std::string running(bool zh, bool value) {
    return t(zh, "Running now: " + bool_text(value), "目前執行中：" + bool_text(value));
}
std::string timeout(bool zh, std::uint32_t seconds) {
    return t(zh, "Idle timeout (s): " + std::to_string(seconds),
             "閒置啟動秒數：" + std::to_string(seconds));
}
std::string secure(bool zh, bool value) {
    return t(zh, "Sign-in required on resume: " + bool_text(value),
             "恢復時需要登入：" + bool_text(value));
}
std::string desktop(bool zh, const std::optional<std::string>& name, const std::string& error) {
    if (name) {
        return t(zh, "Input desktop: " + *name, "目前輸入桌面：" + *name);
    }
    return t(zh, "Input desktop: unreadable (" + error + ")", "目前輸入桌面：無法讀取（" + error + "）");
}
std::string cursor(bool zh, std::optional<std::uint32_t> error) {
    if (error) {
        const auto code = std::to_string(*error);
        return t(zh,
                 "Desktop cursor access: unavailable (Windows error " + code +
                     "); sign-in is still required if locked.",
                 "桌面游標存取：不可用（Windows 錯誤 " + code + "）；若已鎖定仍需登入。");
    }
    return t(zh, "Desktop cursor access: available", "桌面游標存取：可用");
}
std::string pause_state(bool zh, Pause state) {
    switch (state) {
    case Pause::Running:
        return t(zh, "Tool pause: running", "本工具暫停：執行中");
    case Pause::Pending:
        return t(zh, "Tool pause: unfinished recovery record; run screensaver resume",
                 "本工具暫停：有未完成的還原紀錄，請執行 screensaver resume");
    case Pause::Inactive:
        break;
    }
    return t(zh, "Tool pause: not active", "本工具暫停：未啟用");
}
std::string none_running(bool zh) {
    return t(zh, "No screen saver is running.", "目前沒有正在執行的螢幕保護程式。");
}
std::string ended_by_itself(bool zh) {
    return t(zh, "The screen saver ended by itself.", "螢幕保護程式已自行結束。");
}
std::string stopped(bool zh) {
    return t(zh, "Screen saver stopped; the auto-start setting is unchanged.",
             "已停止目前的螢幕保護程式；自動啟動設定維持原值。");
}
} // namespace text

std::string cli_error_text(const std::exception_ptr& error) {
    const bool z = zh();
    std::string message;
    std::optional<std::string> hint;
    try {
        std::rethrow_exception(error);
    } catch (const Error& e) {
        message = error_message(e);
        hint = cli_hint(e, z);
    } catch (const std::exception& e) {
        message = e.what();
    } catch (...) {
        message = "unknown exception";
    }
    std::string out = (z ? "操作失敗：" : "Error: ") + message + "\n";
    if (hint) {
        out += *hint + "\n";
    }
    return trim(out);
}

void Platform::diagnostic(const std::string& line) { std::cerr << line << '\n' << std::flush; }

std::shared_ptr<Platform> windows_platform() {
    static const std::shared_ptr<Platform> platform = std::make_shared<WindowsPlatform>();
    return platform;
}

// ---- screensaver_windows.rs commands ----------------------------------------

void status(Platform& platform, std::string& out) {
    const bool z = zh();
    println(out, text::enabled(z, platform.setting(Setting::Active) != 0));
    println(out, text::running(z, platform.setting(Setting::Running) != 0));
    println(out, text::timeout(z, static_cast<std::uint32_t>(platform.setting(Setting::Timeout))));
    println(out, text::secure(z, platform.setting(Setting::Secure) != 0));
    // Useful diagnostics even when a corrupt recovery record fails the rest.
    print_desktop(platform, out);
    const auto context = Context::open(platform);
    const auto lock = platform.lock(context.logon, 0ms);
    if (!lock) {
        println(out, text::pause_state(z, text::Pause::Running));
    } else if (context.record()) {
        println(out, text::pause_state(z, text::Pause::Pending));
    } else {
        println(out, text::pause_state(z, text::Pause::Inactive));
    }
}

void resume(Platform& platform, std::string& out) {
    const bool z = zh();
    const auto context = Context::open(platform);
    // Keep the signal alive while waiting for the owner, so a resume request
    // is not lost even if the pause is just starting.
    auto event = platform.resume_signal(context.logon);
    event->set();
    const auto lock = platform.lock(context.logon, 5000ms);
    if (!lock) {
        throw Error(ErrorCode::Io,
                    "pause did not finish within 5 seconds; recovery record is preserved");
    }
    // Close the signal handle before releasing the mutex for the next pause.
    event.reset();
    if (context.restore()) {
        println(out, text::restored_from_record(z));
    } else {
        println(out, text::nothing_to_restore(z));
    }
    println(out, text::enabled(z, platform.setting(Setting::Active) != 0));
}

void stop(Platform& platform, std::string& out) {
    const bool z = zh();
    if (platform.setting(Setting::Running) == 0) {
        println(out, text::none_running(z));
        print_desktop(platform, out);
        return;
    }
    const auto closed = platform.close_saver_windows();
    if (closed.posted == 0) {
        if (platform.setting(Setting::Running) == 0) {
            println(out, text::ended_by_itself(z));
            print_desktop(platform, out);
            return;
        }
        if (closed.identity_error) {
            std::rethrow_exception(closed.identity_error);
        }
        throw Error(ErrorCode::PermissionDenied,
                    "no identifiable .scr window on Screen-saver desktop; dismiss it manually");
    }
    const auto started = platform.now();
    while (platform.setting(Setting::Running) != 0) {
        if (platform.now() - started >= 2s) {
            throw Error(ErrorCode::Io, "screen saver did not confirm shutdown within 2 seconds; "
                                       "it may require sign-in");
        }
        platform.sleep(50ms);
    }
    println(out, text::stopped(z));
    print_desktop(platform, out);
}

void pause(Platform& platform, std::uint64_t seconds, const std::function<bool()>& interrupted,
           const std::function<void()>& ready, std::string& out) {
    if (interrupted()) {
        return;
    }
    const bool z = zh();
    const auto context = Context::open(platform);
    const auto lock = platform.lock(context.logon, 0ms);
    if (!lock) {
        throw Error(ErrorCode::InvalidArgument,
                    "another screensaver pause is active; use screensaver resume first");
    }
    if (context.record()) {
        throw Error(ErrorCode::InvalidArgument,
                    "unfinished screensaver recovery record; run screensaver resume first");
    }
    const auto event = platform.resume_signal(context.logon);
    // `interrupted` (the lease) is
    // the only early stop besides the timer and the resume event.
    if (interrupted()) {
        return;
    }
    const auto display = platform.keep_display_awake();
    const Record record{platform.setting(Setting::Active) != 0};
    context.save(record);

    // PauseGuard: restores on every exit path once the record exists.
    struct Guard {
        const Context& context;
        bool restore_on_drop{true};
        explicit Guard(const Context& c) : context(c) {}
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        ~Guard() {
            if (!restore_on_drop) {
                return;
            }
            try {
                (void)context.restore();
            } catch (...) {
                const auto error = std::current_exception();
                std::string message;
                try {
                    std::rethrow_exception(error);
                } catch (const Error& e) {
                    message = error_message(e);
                } catch (const std::exception& e) {
                    message = e.what();
                } catch (...) {
                    message = "unknown exception";
                }
                context.platform.diagnostic(
                    text::restore_failed(zh(), message, path_text(context.journal)));
            }
        }
    } guard(context);

    if (interrupted()) {
        return;
    }
    if (record.original_enabled) {
        context.set_enabled(false);
    }
    if (ready) {
        ready(); // AUTOGUI_PAUSE_READY
    }
    for (const auto& line :
         text::pause_started(z, seconds, record.original_enabled, path_text(context.journal))) {
        println(out, line);
    }
    const auto started = platform.now();
    const auto limit = std::chrono::seconds{static_cast<std::int64_t>(seconds)};
    while (platform.now() - started < limit && !interrupted()) {
        if (event->wait(100ms)) {
            break;
        }
        if (platform.setting(Setting::Active) != 0) {
            throw Error(ErrorCode::PermissionDenied,
                        "screensaver was re-enabled externally; pause ended");
        }
    }
    guard.restore_on_drop = false;
    (void)context.restore();
    println(out, text::pause_finished(z));
}

std::string run_action(Platform& platform, const std::string& action) {
    std::string out;
    try {
        const auto parsed = parse_command({action});
        switch (parsed.command) {
        case Command::Status:
            status(platform, out);
            break;
        case Command::Resume:
            resume(platform, out);
            break;
        case Command::Stop:
            stop(platform, out);
            break;
        case Command::Pause:
        case Command::ManagedPause:
            throw Error(ErrorCode::InvalidArgument, "pause runs through PauseLease");
        }
    } catch (...) {
        throw Error(ErrorCode::Input, cli_error_text(std::current_exception()));
    }
    return trim(out);
}

// ---- Managed helper process ------------------------------------------------

namespace {

constexpr DWORD report_capacity = 4096;
constexpr char ready_byte = '\0';

void create_helper_pipe(OwnedHandle& read, OwnedHandle& write) {
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE read_end = nullptr;
    HANDLE write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &attributes, report_capacity)) {
        throw last_error("CreatePipe(screensaver helper)");
    }
    read.handle = read_end;
    write.handle = write_end;
}

HANDLE inherited_pipe(std::string_view argument) noexcept {
    std::uintptr_t value = 0;
    const auto end = argument.data() + argument.size();
    const auto [parsed, error] = std::from_chars(argument.data(), end, value);
    if (error != std::errc{} || parsed != end || value == 0) {
        return nullptr;
    }
    const auto pipe = reinterpret_cast<HANDLE>(value);
    return GetFileType(pipe) == FILE_TYPE_PIPE ? pipe : nullptr;
}

bool lease_closed(HANDLE pipe) {
    if (PeekNamedPipe(pipe, nullptr, 0, nullptr, nullptr, nullptr)) {
        return false;
    }
    const DWORD code = GetLastError();
    if (code == ERROR_BROKEN_PIPE || code == ERROR_PIPE_NOT_CONNECTED || code == ERROR_NO_DATA) {
        return true;
    }
    throw win_error("PeekNamedPipe(screensaver lease)", code);
}

bool write_report(HANDLE pipe, std::string_view data) noexcept {
    DWORD written = 0;
    return WriteFile(pipe, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
           written == data.size();
}

std::wstring executable_path() {
    std::wstring path(32'768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0) {
        throw last_error("GetModuleFileNameW(screensaver helper)");
    }
    if (length == path.size()) {
        throw Error(ErrorCode::Io, "executable path is too long for the screensaver helper");
    }
    path.resize(length);
    return path;
}

} // namespace

int run_pause_helper(std::string_view seconds, std::string_view lease_pipe,
                     std::string_view report_pipe) noexcept {
    const auto lease_end = inherited_pipe(lease_pipe);
    const auto report_end = inherited_pipe(report_pipe);
    if (!lease_end || !report_end || lease_end == report_end) {
        return 1;
    }
    const OwnedHandle lease(lease_end);
    const OwnedHandle report(report_end);
    try {
        const auto command = parse_command({"pause", std::string(seconds), "--managed"});
        std::string unused_output;
        pause(*windows_platform(), command.seconds, [&] { return lease_closed(lease.handle); },
              [&] {
                  if (!write_report(report.handle, {&ready_byte, 1})) {
                      // A parent that disconnected during startup cannot receive a lease.
                      // Unwind through the same recovery guard.
                      throw Error(ErrorCode::Io, "screensaver helper readiness could not be delivered");
                  }
              },
              unused_output);
        return 0;
    } catch (...) {
        try {
            const auto detail = cli_error_text(std::current_exception());
            (void)write_report(report.handle, std::string_view(detail).substr(0, report_capacity - 1));
        } catch (...) {
            // The process exit status and durable journal remain available.
        }
        return 1;
    }
}

struct PauseLease::Child {
    OwnedHandle process;
    OwnedHandle lease_write;
    OwnedHandle report_read;

    Child() = default;
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    static std::unique_ptr<Child> launch(std::uint64_t seconds) {
        auto child = std::make_unique<Child>();
        OwnedHandle lease_read;
        OwnedHandle report_write;
        create_helper_pipe(lease_read, child->lease_write);
        create_helper_pipe(child->report_read, report_write);
        if (!SetHandleInformation(child->lease_write.handle, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(child->report_read.handle, HANDLE_FLAG_INHERIT, 0)) {
            throw last_error("SetHandleInformation(screensaver helper)");
        }

        // Only these pipe ends reach the child. An inherited MCP stream
        // could prevent the host from seeing EOF when the server dies.
        std::array<HANDLE, 2> inherited{lease_read.handle, report_write.handle};
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (bytes == 0) {
            throw last_error("InitializeProcThreadAttributeList(screensaver helper)");
        }
        std::vector<std::uintptr_t> storage((bytes + sizeof(std::uintptr_t) - 1) /
                                            sizeof(std::uintptr_t));
        const auto list = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes)) {
            throw last_error("InitializeProcThreadAttributeList(screensaver helper)");
        }
        const std::unique_ptr<_PROC_THREAD_ATTRIBUTE_LIST,
                              decltype(&DeleteProcThreadAttributeList)> attributes(
            list, &DeleteProcThreadAttributeList);
        if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       inherited.data(), sizeof(inherited), nullptr, nullptr)) {
            throw last_error("UpdateProcThreadAttribute(screensaver helper)");
        }

        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = list;
        PROCESS_INFORMATION handles{};
        const auto executable = executable_path();
        auto command = L"\"" + executable + L"\" " + widen(pause_helper_command) + L" " +
                       std::to_wstring(seconds) + L" " +
                       std::to_wstring(reinterpret_cast<std::uintptr_t>(lease_read.handle)) + L" " +
                       std::to_wstring(reinterpret_cast<std::uintptr_t>(report_write.handle));
        if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                            EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr,
                            &startup.StartupInfo, &handles)) {
            throw last_error("CreateProcessW(screensaver helper)");
        }
        child->process.handle = handles.hProcess;
        const OwnedHandle thread(handles.hThread);
        return child;
    }

    bool running() const {
        const DWORD state = WaitForSingleObject(process.handle, 0);
        if (state == WAIT_FAILED) {
            throw last_error("WaitForSingleObject(screensaver helper)");
        }
        return state == WAIT_TIMEOUT;
    }

    bool await_ready() const {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            char first = 0;
            DWORD peeked = 0;
            if (!PeekNamedPipe(report_read.handle, &first, 1, &peeked, nullptr, nullptr)) {
                return false;
            }
            if (peeked != 0) {
                return first == ready_byte && running();
            }
            const DWORD state = WaitForSingleObject(process.handle, 25);
            if (state != WAIT_TIMEOUT) {
                return false;
            }
        }
        return false;
    }

    ~Child() noexcept {
        lease_write.reset(); // the worker owns no copy of the write end
        if (!process.handle) {
            return;
        }
        const auto wait = WaitForSingleObject(process.handle, 5000);
        try {
            if (wait == WAIT_TIMEOUT) {
                std::cerr << "pause helper is still restoring; recovery journal is preserved\n";
                return;
            }
            DWORD code = 0;
            if (wait == WAIT_OBJECT_0 && GetExitCodeProcess(process.handle, &code) && code == 0) {
                return;
            }
            std::array<char, report_capacity> buffer{};
            DWORD available = 0;
            DWORD read = 0;
            if (PeekNamedPipe(report_read.handle, nullptr, 0, nullptr, &available, nullptr) &&
                available > 0 &&
                ReadFile(report_read.handle, buffer.data(), std::min(available, report_capacity),
                         &read, nullptr) && read > 0) {
                std::string_view detail(buffer.data(), read);
                if (detail.front() == ready_byte) {
                    detail.remove_prefix(1);
                }
                if (!detail.empty()) {
                    std::cerr << detail << '\n';
                }
            }
            std::cerr << "pause helper failed; run screensaver resume after unlocking Windows\n";
        } catch (...) {
            // A diagnostic must never stop lease cleanup.
        }
    }
};

PauseLease::PauseLease(std::unique_ptr<Child> child) : child_(std::move(child)) {}

PauseLease PauseLease::start(std::uint64_t seconds) {
    PauseLease lease(Child::launch(seconds));
    if (!lease.child_->await_ready()) {
        throw Error(ErrorCode::Input,
                    "pause helper did not start; see stderr and screensaver status");
    }
    return lease;
}

// ---- In-process pause worker for the injected platform ---------------------

struct PauseLease::Shared {
    std::shared_ptr<Platform> platform;
    std::atomic<bool> interrupted{false};
    std::mutex mutex;
    std::condition_variable changed;
    bool ready{false};
    bool finished{false};
    bool success{false};
};

PauseLease::PauseLease(std::shared_ptr<Shared> shared, std::thread worker)
    : shared_(std::move(shared)), worker_(std::move(worker)) {}

PauseLease PauseLease::start(std::shared_ptr<Platform> platform, std::uint64_t seconds) {
    auto shared = std::make_shared<Shared>();
    shared->platform = std::move(platform);
    std::thread worker([shared, seconds] {
        bool ok = false;
        try {
            std::string out; // the helper's stdout is drained, not shown
            pause(*shared->platform, seconds, [&shared] { return shared->interrupted.load(); },
                  [&shared] {
                      const std::lock_guard lock(shared->mutex);
                      shared->ready = true;
                      shared->changed.notify_all();
                  },
                  out);
            ok = true;
        } catch (...) {
            shared->platform->diagnostic(cli_error_text(std::current_exception()));
        }
        const std::lock_guard lock(shared->mutex);
        shared->finished = true;
        shared->success = ok;
        shared->changed.notify_all();
    });
    PauseLease lease(shared, std::move(worker));
    bool started = false;
    {
        std::unique_lock lock(shared->mutex);
        shared->changed.wait_for(lock, 5s, [&] { return shared->ready || shared->finished; });
        started = shared->ready && !shared->finished;
    }
    if (!started) {
        // `lease` is destroyed here: the pause is interrupted and restores.
        throw Error(ErrorCode::Input,
                    "pause helper did not start; see stderr and screensaver status");
    }
    return lease;
}

PauseLease::PauseLease(PauseLease&& other) noexcept
    : child_(std::move(other.child_)), shared_(std::move(other.shared_)),
      worker_(std::move(other.worker_)) {}

PauseLease& PauseLease::operator=(PauseLease&& other) noexcept {
    if (this != &other) {
        release();
        child_ = std::move(other.child_);
        shared_ = std::move(other.shared_);
        worker_ = std::move(other.worker_);
    }
    return *this;
}

PauseLease::~PauseLease() { release(); }

bool PauseLease::running() const {
    if (child_) {
        return child_->running();
    }
    if (!shared_ || !worker_.joinable()) {
        return false;
    }
    const std::lock_guard lock(shared_->mutex);
    return !shared_->finished;
}

void PauseLease::release() noexcept {
    child_.reset();
    if (!shared_ || !worker_.joinable()) {
        return;
    }
    // The injected platform uses a thread rather than Win32 pipe EOF.
    shared_->interrupted.store(true);
    bool finished = false;
    bool success = false;
    {
        std::unique_lock lock(shared_->mutex);
        finished = shared_->changed.wait_for(lock, 5s, [this] { return shared_->finished; });
        success = shared_->success;
    }
    try {
        if (finished) {
            worker_.join();
            if (!success) {
                shared_->platform->diagnostic(
                    "pause helper failed; run screensaver resume after unlocking Windows");
            }
        } else {
            shared_->platform->diagnostic(
                "pause helper is still restoring; recovery journal is preserved");
            worker_.detach(); // it owns everything it uses through `shared`
        }
    } catch (...) {
        // join/detach failures and diagnostic output never escape a destructor.
    }
}

} // namespace screensaver

// ---- the MCP tool -----------------------------------------------------------

ToolResult call_screensaver(Session& session, const std::string& /*name*/, const json& args,
                            const Check& check_in) {
    using autogui::Error;
    using autogui::ErrorCode;
    const Check check = check_in ? check_in : Check([] {});
    std::optional<std::string> action;
    std::optional<std::uint64_t> seconds;
    screensaver::visit_struct(args, {"action", "seconds"}, "struct Saver",
                              [&](const std::string& key, const json& v) {
                                  if (key == "action") {
                                      action = to_string(v);
                                  } else if (!v.is_null()) {
                                      seconds = to_u64(v);
                                  }
                              });
    if (!action) {
        invalid_arguments("missing field `action`");
    }
    auto& state = screensaver_state(session);
    const auto platform = state.platform ? state.platform : screensaver::windows_platform();
    if (*action == "pause") {
        const auto length = seconds.value_or(900);
        if (length < 1 || length > 86'400) {
            throw Error(ErrorCode::InvalidArgument, "seconds must be 1..86400");
        }
        if (state.pause && state.pause->running()) {
            throw Error(ErrorCode::InvalidArgument,
                        "this session already owns a pause; resume first");
        }
        state.pause.reset();
        check();
        auto lease = state.platform ? screensaver::PauseLease::start(platform, length)
                                    : screensaver::PauseLease::start(length);
        check(); // cancellation during startup drops the lease and restores
        state.pause = std::move(lease);
        return ToolResult{json{
            {"paused", true},
            {"seconds", length},
            {"restore", "timer, resume, or MCP disconnection"},
        }};
    }
    if (seconds || (*action != "status" && *action != "resume" && *action != "stop")) {
        throw Error(ErrorCode::InvalidArgument, "screensaver status|pause [seconds]|resume|stop");
    }
    check();
    auto status_text = screensaver::run_action(*platform, *action);
    if (*action == "resume") {
        state.pause.reset();
    }
    return ToolResult{json{{"action", *action}, {"status_text", std::move(status_text)}}};
}

} // namespace cppautogui::native::parity
