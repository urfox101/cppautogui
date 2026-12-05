#pragma once
// The `screensaver` tool. Port of rsautogui crates/control/src/mcp/
// screensaver.rs, commands/screensaver.rs and commands/screensaver_windows.rs
// (commit 3e52013).
//
// status/resume/stop run on the calling thread. A real pause runs in a
// hidden helper process so loss of the MCP process closes the lease pipe
// and the helper can still restore the setting. The named mutex, resume
// event and recovery journal are shared with rsautogui.
//
// Every Win32 call goes through screensaver::Platform so the algorithms are
// testable without touching the user's settings.

#include "session.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace cppautogui::native::parity {

namespace screensaver {

// commands/screensaver.rs Command.
enum class Command { Status, Pause, ManagedPause, Resume, Stop };
struct ParsedCommand {
    Command command{Command::Status};
    std::uint64_t seconds{0}; // Pause and ManagedPause only
    bool operator==(const ParsedCommand&) const = default;
};
// CLI arguments after "screensaver": status|pause [1..86400] [--managed]|
// resume|stop. InvalidArgument "use screensaver status|pause [1..86400
// seconds]|resume|stop" otherwise.
[[nodiscard]] ParsedCommand parse_command(const std::vector<std::string>& args);

// The durable recovery record (journal) of one pause.
struct Record {
    bool original_enabled{false};
    [[nodiscard]] std::string encode(const std::string& logon) const;
    // InvalidArgument for a foreign logon or a corrupt record.
    [[nodiscard]] static Record decode(const std::string& text, const std::string& logon);
    bool operator==(const Record&) const = default;
};
// A pause that found the setting already off never owns a setting change.
[[nodiscard]] bool needs_restore(const Record& record, bool currently_enabled) noexcept;

// AUTOGUI_LANG starting with "zh" (case-insensitive) selects Chinese.
[[nodiscard]] bool zh();

// User-facing messages, English or Traditional Chinese (screensaver.rs text).
namespace text {
enum class Pause { Running, Pending, Inactive };
[[nodiscard]] std::string restore_failed(bool zh, const std::string& error,
                                         const std::string& journal);
[[nodiscard]] std::vector<std::string> pause_started(bool zh, std::uint64_t seconds, bool enabled,
                                                     const std::string& journal);
[[nodiscard]] std::string pause_finished(bool zh);
[[nodiscard]] std::string restored_from_record(bool zh);
[[nodiscard]] std::string nothing_to_restore(bool zh);
[[nodiscard]] std::string enabled(bool zh, bool value);
[[nodiscard]] std::string running(bool zh, bool value);
[[nodiscard]] std::string timeout(bool zh, std::uint32_t seconds);
[[nodiscard]] std::string secure(bool zh, bool value);
// `error` is the error text when the input desktop is unreadable.
[[nodiscard]] std::string desktop(bool zh, const std::optional<std::string>& name,
                                  const std::string& error = {});
// `error` is the Windows error code when the cursor is unavailable.
[[nodiscard]] std::string cursor(bool zh, std::optional<std::uint32_t> error);
[[nodiscard]] std::string pause_state(bool zh, Pause state);
[[nodiscard]] std::string none_running(bool zh);
[[nodiscard]] std::string ended_by_itself(bool zh);
[[nodiscard]] std::string stopped(bool zh);
} // namespace text

// The CLI's stderr for a failed command (cli/errors.rs report, text form):
// "Error: <message>" plus the hint line, trimmed.
[[nodiscard]] std::string cli_error_text(const std::exception_ptr& error);

enum class Setting { Active, Running, Timeout, Secure };

// The Win32 primitives of screensaver_windows.rs. Errors are thrown as
// autogui::Error with rsautogui's win_error mapping.
class Platform {
  public:
    // An owned named-mutex acquisition, display-awake request, etc.
    class Handle {
      public:
        virtual ~Handle() = default;
    };
    // The auto-reset named resume event.
    class Signal {
      public:
        virtual ~Signal() = default;
        virtual void set() = 0;
        // True when signalled within `wait`.
        virtual bool wait(std::chrono::milliseconds wait) = 0;
    };
    struct CloseResult {
        int posted{0};
        std::exception_ptr identity_error{};
    };

    Platform() = default;
    Platform(const Platform&) = delete;
    Platform& operator=(const Platform&) = delete;
    virtual ~Platform() = default;

    // SPI_GETSCREENSAVE{ACTIVE,RUNNING,TIMEOUT,SECURE}.
    virtual std::int32_t setting(Setting which) = 0;
    // SPI_SETSCREENSAVEACTIVE with fWinIni=0 (session value only).
    virtual void set_active(bool enabled) = 0;
    // Logon id + logon time ("%08x%08x-%016x").
    virtual std::string logon() = 0;
    // %LOCALAPPDATA%; InvalidArgument "LOCALAPPDATA is unavailable".
    virtual std::filesystem::path local_app_data() = 0;
    // Local\AutoGui.ScreenSaver.<logon>.Mutex, waited for `wait`; nullptr on
    // timeout. Must be released on the acquiring thread.
    virtual std::unique_ptr<Handle> lock(const std::string& logon,
                                         std::chrono::milliseconds wait) = 0;
    // Local\AutoGui.ScreenSaver.<logon>.Resume.
    virtual std::unique_ptr<Signal> resume_signal(const std::string& logon) = 0;
    // ES_CONTINUOUS | ES_DISPLAY_REQUIRED for the calling thread.
    virtual std::unique_ptr<Handle> keep_display_awake() = 0;
    // Name of the input desktop.
    virtual std::string input_desktop() = 0;
    // GetCursorPos failure code, or nullopt when the cursor is readable.
    virtual std::optional<std::uint32_t> cursor_error() = 0;
    // Posts WM_CLOSE to .scr windows on the Screen-saver desktop.
    virtual CloseResult close_saver_windows() = 0;
    virtual std::chrono::steady_clock::time_point now() = 0;
    virtual void sleep(std::chrono::milliseconds duration) = 0;
    // One diagnostic line for the server's stderr (the helper's stderr).
    virtual void diagnostic(const std::string& line);
};

// The real Win32 platform (shared, stateless).
[[nodiscard]] std::shared_ptr<Platform> windows_platform();

// Internal child process entry point. Arguments identify the duration and
// the two pipe ends inherited from the MCP server.
inline constexpr std::string_view pause_helper_command = "--screensaver-pause-helper";
int run_pause_helper(std::string_view seconds, std::string_view lease_pipe,
                     std::string_view report_pipe) noexcept;

// The CLI commands. Each appends what the CLI prints on stdout to `out`.
void status(Platform& platform, std::string& out);
void resume(Platform& platform, std::string& out);
void stop(Platform& platform, std::string& out);
// `screensaver pause N --managed`: runs until the timer, a resume signal or
// `interrupted`; `ready` runs once the setting change is in effect
// (AUTOGUI_PAUSE_READY). Restores on every exit path after an owned change.
void pause(Platform& platform, std::uint64_t seconds, const std::function<bool()>& interrupted,
           const std::function<void()>& ready, std::string& out);
// Runs status/resume/stop as `<exe> screensaver <action>` would: returns
// its trimmed stdout, or throws Input with its trimmed stderr.
[[nodiscard]] std::string run_action(Platform& platform, const std::string& action);

// A running managed pause. Destroying it interrupts the pause, which
// restores the user's setting, waiting up to 5 seconds.
class PauseLease {
  public:
    // Starts a hidden child process and waits up to 5 seconds for readiness.
    [[nodiscard]] static PauseLease start(std::uint64_t seconds);
    // Unit tests inject a platform and exercise the same pause in a worker.
    [[nodiscard]] static PauseLease start(std::shared_ptr<Platform> platform,
                                          std::uint64_t seconds);

    PauseLease(PauseLease&& other) noexcept;
    PauseLease& operator=(PauseLease&& other) noexcept;
    PauseLease(const PauseLease&) = delete;
    PauseLease& operator=(const PauseLease&) = delete;
    ~PauseLease();

    // True while the helper is still running.
    [[nodiscard]] bool running() const;

  private:
    struct Child;
    struct Shared;
    explicit PauseLease(std::unique_ptr<Child> child);
    PauseLease(std::shared_ptr<Shared> shared, std::thread worker);
    void release() noexcept;

    std::unique_ptr<Child> child_;
    std::shared_ptr<Shared> shared_;
    std::thread worker_;
};

} // namespace screensaver

// Per-session screensaver state (rsautogui Session::pause). Declare-order
// matters: `pause` is destroyed (and restores) before `platform`.
struct ScreensaverState {
    // nullptr selects screensaver::windows_platform(); tests inject fakes.
    std::shared_ptr<screensaver::Platform> platform{};
    std::optional<screensaver::PauseLease> pause{};
};

// Defined by the session integration, e.g.
//   return session.modules().get<ScreensaverState>("screensaver");
[[nodiscard]] ScreensaverState& screensaver_state(Session& session);

// The `screensaver` tool. The stop latch rule (status and resume stay
// allowed after Ctrl+Alt+F12; pause and stop are refused) is applied by
// Session::call before this runs.
ToolResult call_screensaver(Session& session, const std::string& name, const nlohmann::json& args,
                            const Check& check);

} // namespace cppautogui::native::parity
