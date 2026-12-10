# cppautogui 0.5.2

A C++20 desktop automation CLI and binary SDK based on [rsautogui](https://github.com/urtiger101-tw/rsautogui). The Windows CLI provides a native Win32 backend for mouse, keyboard and screen operations. The Linux build provides a simulated desktop through FakeBackend. Both packages include a local MCP server that communicates over standard input and output.

**Free for personal, non-commercial use. Commercial use requires a separate paid license.** See the [license](https://github.com/urfox101/cppautogui/blob/v0.5.2/LICENSE.txt). [Request commercial terms](https://github.com/urfox101/cppautogui/issues/new). Issues are public, so omit private business details from your initial inquiry.

## Install

Download the [Windows x64 installer](https://github.com/urfox101/cppautogui/releases/download/v0.5.2/cppautogui-v0.5.2-windows-x86_64-setup.exe) and run it under your Windows account. Setup displays the license and installs into `%LOCALAPPDATA%\Programs\cppautogui` by default. Open **cppautogui command-line help** from the Start menu to use the CLI. In PowerShell, you can also use its full path:

```powershell
$cli = "$env:LOCALAPPDATA\Programs\cppautogui\bin\cppautogui-control.exe"
& $cli --version
& $cli doctor
```

To configure an MCP client, use the absolute path to the CLI as the command and pass the single argument `mcp`. The server uses stdio. To uninstall, open **Settings → Apps → Installed apps → cppautogui → Uninstall**.

For portable use, download the [Windows and Linux SDK ZIP](https://github.com/urfox101/cppautogui/releases/download/v0.5.2/cppautogui-v0.5.2-sdk.zip). The [release checksums](https://github.com/urfox101/cppautogui/releases/download/v0.5.2/SHA256SUMS.txt) cover both downloads. On Windows, use `Get-FileHash -Algorithm SHA256 <file>` to compare a download. On Linux, extract the ZIP and run:

```sh
cd cppautogui-v0.5.2
sha256sum -c SHA256SUMS.txt
./linux-x86_64/cppautogui-control --version
./linux-x86_64/cppautogui-control doctor
```

The Linux files are the 0.3.2 build, so that CLI reports 0.3.2 and offers the original 13 tools on its simulated desktop. The Windows CLI is 0.5.2.

## C++ SDK

The portable archive contains 20 public headers under `include/autogui` and a static `libautogui.a` for each platform. The installer places Windows binaries in `bin`, the archive in `lib`, and headers in `include`. The Windows library was compiled with GCC 12 POSIX (MinGW-w64). The Linux CLI requires x86-64, glibc 2.34 or later and libstdc++ providing GLIBCXX_3.4.29.

The [C++ example](https://github.com/urfox101/cppautogui/blob/v0.5.2/tests/sdk_consumer.cpp) exercises the simulated backend without interacting with your desktop. The Linux static archive contains GCC 12 LTO bytecode. Install g++-12 for the SDK example. GCC 13 fails at link time with an incompatible LTO version. From the repository root:

```sh
g++-12 -std=c++20 -I include tests/sdk_consumer.cpp linux-x86_64/libautogui.a -pthread -o sdk-consumer
./sdk-consumer
```

On Windows, the tested example links with MinGW-w64 GCC 16.2 UCRT using `windows-x86_64/libautogui.a -lgdi32 -luser32` and `-static`. Code using `action_log.hpp` can fail to link with that compiler because the supplied archive references an older libstdc++ codecvt ABI. The prebuilt Windows executables run independently of the SDK consumer's compiler. Native UI Automation (UIA) is unavailable in this MinGW build.

## Build the installer

### Windows native MCP server

The Windows source under `native/` links the 0.3.2 C++ SDK. Its `mcp` command serves the rsautogui tool contract described in the next section and still accepts the original 13 tools' arguments. With the original arguments, call `capture` with `{}` for the full primary screen or `{"max_width":960}` for a smaller image. The result includes a PNG image block plus `structuredContent.image`, `region`, `scale`, and a single-use `capture_id` valid for 60 seconds. Send `pointer_move`, `click_at`, or `drag` coordinates in pixels of the returned image. The server maps them to physical desktop pixels. A `run` batch returns each step's metadata and the last captured PNG. Use `screen_size` and `cursor_position` for physical pixels without capturing an image.

Build on Windows x64 with CMake, Ninja and the **GCC 12 POSIX/MSVCRT** compiler used by the static SDK. The CI workflow pins the WinLibs 12.2.0 archive and checksum. Put that compiler's `bin` directory on your build shell's PATH. Configure, run tests, and stage the replacement CLI before building the installer:

```powershell
cmake -S native -B dist/visual-native -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++
cmake --build dist/visual-native
ctest --test-dir dist/visual-native --output-on-failure
cmake --install dist/visual-native --prefix dist/visual-stage
.\packaging\build-windows-installer.ps1 -Version 0.5.2 -DistributionRoot dist/visual-stage
```

The first configuration downloads the checksum-pinned nlohmann/json 3.12.0 header. For an offline build, place the upstream release's `json.hpp` at `dist/visual-native/deps/nlohmann/json.hpp` before configuring. On an interactive Windows desktop, `python tests/visual_mcp_smoke.py dist/visual-native/cppautogui-control.exe` validates actual pixels using a temporary test window. Add `--pointer` to test pointer routing in that window with the mouse idle. Run the development CLI directly with `dist\visual-native\cppautogui-control.exe mcp`, or install the resulting per-user setup. The static libraries, headers and Linux files are unchanged from 0.3.2.

### rsautogui tool contract

`tools/list` returns the 27 tool definitions of rsautogui at commit 3e52013 unchanged (name, title, description, input and output schema, read-only annotation), followed by the `screen_size` extension and the 14 cua extensions described in the next section. The reference copy is `native/parity/rsautogui_tools.json`. The tools are:

- **Session and displays:** `session_status`, `cursor_position`, `displays_list`, `display_capture`.
- **Windows:** `windows_list`, `window_wait`, `window_control`, `window_to_display`, `app_launch`.
- **Capture and pointer:** `capture`, `click_at`, `pointer_move`, `drag`, `drag_path`, `scroll`, `wait_change`.
- **Recognition:** `locate`, `click_image`.
- **Keyboard and clipboard:** `type_text`, `hotkey`, `paste_text`.
- **UI Automation:** `ui_snapshot`, `ui_click`, `ui_set_value`, `ui_wait`.
- **Other:** `screensaver`, `run`.

List windows or displays first. Each listing returns references (`w1-0`, `d1-0`) that are valid for this connection until the next listing. Pass a reference as `target` or `display`. A capture returns a `capture_id` that one pointer call may use within 60 seconds. Only the latest capture is usable, and any call that can change focus, pixels or references retires it. Before a click the server compares the pixels around the point with the capture and refuses when they changed. Errors return `structuredContent` with `code`, `message`, `hint` and `retryable`. `app_launch` is refused unless the server's environment has `AUTOGUI_ALLOW_LAUNCH=1`. Ctrl+Alt+F12 stops all input for the rest of the connection.

Calls in the 0.3.2 shape take the earlier code path with its earlier results. The server picks the path from the arguments:

| Tool | 0.3.2 shape, still accepted | rsautogui shape |
|---|---|---|
| `capture`, `click_at`, `pointer_move`, `drag`, `scroll` | no `target` and no `display` (primary monitor; `drag` uses `x1`/`y1`/`x2`/`y2`, `scroll` uses `dx`/`dy`) | `target` or `display` given |
| `type_text` | no `target` | `target` given |
| `hotkey` | no `target` and no `presses` | `target` or `presses` given |
| `wait_change` | only `timeout_ms`, or no arguments | any of `target`, `display`, `region`, `threshold`, `tolerance`, `settle_ms`, `timeout` |
| `screensaver` | no `action` | `action` given |
| `run` | steps with flattened arguments | `image` or `settle_ms` given, or a step with `arguments` |

`session_status` and `cursor_position` return the rsautogui fields together with the 0.3.2 ones. A capture from either path retires a capture from the other.

### Windows session settings and recovery

The click-through computer-use notice stays visible during a tool call and for 15 seconds after activity ends. Ctrl+Alt+F12 hides it and stops input for that MCP connection. The notice appears on Windows desktops that support excluding it from screenshots. Tools that bring a target to the foreground share the same Win32 activation code, including a bounded responsiveness check before attaching to the foreground application's input queue. Windows may still refuse focus. An app that hangs during the attached-queue calls can delay the result.

The notice and action log default to on. Edit `%LOCALAPPDATA%\AutoGui\settings.json` with `{"overlay": false, "action_log": false}` to turn both off. Settings changes apply at the next tool call. Set `AUTOGUI_OVERLAY` or `AUTOGUI_ACTION_LOG` to `1` or `0` in the MCP host's environment to override the corresponding file value.

The action log goes to `%LOCALAPPDATA%\AutoGui\logs\actions-YYYY-MM-DD.jsonl`. Each tool call and executed batch step records the accepted argument fields, elapsed time, and outcome. Text arguments become character counts, and application launch arguments become an argument count. Logs are retained for 30 days.

`screensaver pause` starts a hidden helper that restores the setting on timeout, `resume`, or loss of the MCP server process. If both processes are terminated together or Windows refuses restoration, the journal remains available to `screensaver` with `action: "resume"` from a new connection.

Scaled PNGs produced by the Windows Imaging Component can differ slightly from rsautogui's pixels. Size and coordinate mapping are the same.

`python tests/parity_mcp_smoke.py dist/visual-native/cppautogui-control.exe` checks this contract using read-only tools. Add `--pointer` to also move the pointer through a display capture.

### cua extensions

Inspired by the cua-driver tool set of [trycua/cua](https://github.com/trycua/cua). These 14 tools are appended after `screen_size`; the rsautogui definitions above are unchanged.

| Tool | What it does | Still runs after stop chord | Keeps capture proof |
| --- | --- | --- | --- |
| `key_down` | Holds a key down on a window target. | No | No |
| `key_up` | Releases a key held by `key_down`. | Yes | No |
| `mouse_down` | Presses a mouse button, optionally moving first. | No | No |
| `mouse_up` | Releases a mouse button, optionally moving first. | Only without coordinates | No |
| `release_inputs` | Releases every key and button this connection holds. If any release fails, returns an error and keeps that input held for a retry. | Yes | No |
| `clipboard_read` | Returns the clipboard's Unicode text. | Yes | Yes |
| `clipboard_write` | Places Unicode text on the clipboard without pasting it. | No | No |
| `zoom` | Returns a full-resolution PNG of a rectangle of the latest capture. | Yes | Yes |
| `get_window_state` | Returns the UI Automation tree and a PNG with a new `capture_id`. | No | Yes, replaced by its new capture |
| `list_apps` | Lists processes that own visible top-level windows. | Yes | Yes |
| `health_report` | Reports version, Windows build, DPI, session, UI Automation, displays and stop state. | Yes | Yes |
| `start_recording` | Records later tool calls of this connection as a trajectory. | Yes | Yes |
| `stop_recording` | Stops the trajectory and returns its folder and step count. | Yes | Yes |
| `recording_status` | Reports whether a trajectory is being recorded, its folder and step count. | Yes | Yes |

- Held keys and buttons are released by `key_up`, `mouse_up`, `release_inputs`, the stop chord and the end of the connection. If a release fails, the call returns an error and the key or button stays recorded as held, so a later call can retry it. When a background watcher detects the latched stop chord, it tries to release held input without another tool call, even while a read-only call such as `wait_change` is still running. At most 8 keys stay held at once.
- The action log and trajectory JSONL redact typed and clipboard payloads. Recorded screenshots can contain text visible on the desktop.
- `zoom` reads the stored frame of the latest capture and takes no new screenshot, so its `capture_id` stays usable.
- A recording goes to `%LOCALAPPDATA%\AutoGui\recordings\<UTC time>` unless `start_recording` gets a `directory`. The folder holds `trajectory.jsonl`, one line per call, and the PNG images returned by those calls.

`python tests/cua_mcp_smoke.py dist/visual-native/cppautogui-control.exe` checks the definitions and argument validation, and runs the read-only tools, clipboard round trip and recording. Add `--pointer` to also move the pointer, hold and release shift, and make one middle-button click at the current pointer position.

### Rebuild the published 0.3.2 installer

The `windows-x86_64` and `linux-x86_64` folders of this repository hold the v0.3.2 binaries. To rebuild the installer on Windows with Inno Setup 6.3 or later:

```powershell
.\packaging\build-windows-installer.ps1 -Version 0.3.2
```

The setup executable is written to `dist`. Use `-CompilerPath` to select ISCC.exe and `-OutputDirectory` to change the destination. The installer uses the SDK files shipped in this repository. The matching C++ implementation and its original CMake/CTest suite are unavailable in this distribution.

[Release notes](https://github.com/urfox101/cppautogui/blob/v0.5.2/docs/releases/v0.5.2.md) · [Third-party notices](https://github.com/urfox101/cppautogui/blob/v0.5.2/THIRD-PARTY-NOTICES.txt)
