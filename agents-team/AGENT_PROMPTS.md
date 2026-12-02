# Agents Team Lane Contracts

Use `python3 agents-team/worktree_lanes.py plan --lanes agents-team/lanes.json` before launching any parallel agents.

## Wave 1 — `core-foundation` (`lane/core-foundation`, `../wt-core-foundation`)
- **Owner**: `claude-code`
- **Allowed Write Surfaces**: `CMakeLists.txt`, `.clang-format`, `include/autogui/{error,types,settings,failsafe,stop,tween,keys,backend}.hpp`, `src/{types,failsafe,stop,tween,keys,backend}.cpp`, `tests/{test_framework.hpp,test_core.cpp}`
- **Goal**: Establish C++20 target-based CMake foundation, core value types, fail-safe, `StopLatch`, easing curves, key normalization, and `Backend`/`FakeBackend`/`Win32Backend`.

## Wave 2 (Parallel) — `vision-locate` (`lane/vision-locate`, `../wt-vision-locate`)
- **Owner**: `codex`
- **Allowed Write Surfaces**: `include/autogui/{diff,locate}.hpp`, `src/{diff,locate}.cpp`, `tests/test_vision.cpp`
- **Goal**: Implement `diff_frames` and multi-threaded exact/NCC `locate_in`/`locate_all_in` with overlap suppression and cancellation callback support.

## Wave 2 (Parallel) — `gui-win32-control` (`lane/gui-win32-control`, `../wt-gui-win32-control`)
- **Owner**: `claude-code`
- **Allowed Write Surfaces**: `include/autogui/{gui,window,clipboard,dpi,autogui}.hpp`, `src/{gui,window,clipboard,dpi}.cpp`, `tests/test_gui.cpp`
- **Goal**: Implement `AutoGui`, RAII `KeyHold`, `DpiGuard`, TOCTOU-safe Win32 clipboard, and Win32 `Window` control with unified `stop_key` + corner fail-safe enforcement.

## Wave 2 (Parallel) — `mcp-cli-server` (`lane/mcp-cli-server`, `../wt-mcp-cli-server`)
- **Owner**: `gemini-cli`
- **Allowed Write Surfaces**: `include/autogui/mcp_server.hpp`, `src/mcp_server.cpp`, `apps/autogui_cli.cpp`, `examples/cheat_sheet.cpp`, `tests/test_mcp.cpp`
- **Goal**: Implement bounded 1 MiB JSON-RPC 2.0 MCP stdio server with UTF-8 BOM stripping, lock-free `CancelToken`, CLI (`cppautogui-control`), and `cheat_sheet` example.

## Wave 3 — `integration-docs` (`lane/integration-docs`, `../wt-integration-docs`)
- **Owner**: `claude-code`
- **Allowed Write Surfaces**: `CMakeLists.txt`, `README.md`, `agents-team/**`
- **Goal**: Wire all Wave 2 modules into unified CMake targets, run full CTest + ASan/UBSan + CLI smoke checks, and publish `MERGE_REPORT.md`.
