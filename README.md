# cppautogui

Modern C++20 rewrite of [rsautogui](https://github.com/urtiger101-tw/rsautogui), built and integrated through a multi-agent Git Worktree workflow (`agents-team/`).

## Highlights

- **Modern C++20 & RAII**: Zero raw owning pointers or manual `new`/`delete`. `KeyHold`, `DpiGuard`, `ClipboardGuard`, `GlobalLockGuard`, and `std::jthread`-based `StopLatch` guarantee deterministic cleanup on all paths.
- **Safety & Performance Fixes Built-in**:
  - Unified `AutoGui::check_safety()` and `WindowSettings::stop_key` enforce both corner fail-safe and `Ctrl+Alt+F12` emergency stop across all mouse, keyboard, screenshot, and window mutations.
  - Windows clipboard (`src/clipboard.cpp`) opens the clipboard *before* calling `IsClipboardFormatAvailable(CF_UNICODETEXT)` to eliminate the TOCTOU race condition.
  - Windows `EnumWindows` (`src/window.cpp`) reuses a single `DpiGuard` and internal `rect_raw()` to avoid per-window DPI syscalls.
  - Zero-copy row slicing in `Screenshot::region()`, in-place BGRA→RGB conversion in `Win32Backend::capture()`, and lock-free `CancelToken` (`std::atomic<bool>`) in the MCP stdio server.
- **Zero External Dependencies**: Pure C++20 STL + Win32 API (under `#ifdef _WIN32`), with a cross-platform `FakeBackend` for deterministic unit and integration testing on Linux/macOS/Windows.

## Quick Build & Test

```bash
# Configure & Build (Ninja)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DAUTOGUI_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure

# Build & Run with AddressSanitizer + UndefinedBehaviorSanitizer (Linux/Clang/GCC)
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DAUTOGUI_BUILD_TESTS=ON -DAUTOGUI_ENABLE_SANITIZERS=ON
cmake --build build-asan
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  ctest --test-dir build-asan --output-on-failure
```

## CLI & MCP Usage

```bash
./build/cppautogui-control --help
./build/cppautogui-control doctor
./build/cppautogui-control mcp
```

## Agents Team Workflow (`agents-team/`)

This repository was constructed using isolated Git worktrees and disjoint write-surface lanes:

- `agents-team/lanes.json`: 3-wave, 5-lane dependency graph (`core-foundation` → parallel `vision-locate`, `gui-win32-control`, `mcp-cli-server` → `integration-docs`).
- `agents-team/worktree_lanes.py`: Zero-dependency validator and worktree lifecycle helper (`plan`, `prepare`, `status`).
- `agents-team/AGENT_PROMPTS.md`: Ready-to-use lane contracts for multi-CLI agent orchestration.
- `agents-team/MERGE_REPORT.md`: Wave-by-wave merge gate and sanitizer verification report.

Inspect the preserved wave merge history with:

```bash
git log --graph --oneline --decorate
```
