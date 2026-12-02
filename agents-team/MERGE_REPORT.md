# Agents Team Merge & Verification Report (`cppautogui` Full Edition)

## Multi-Agent Team Roster & Deliverables
1. **Win32/UIA Engineer** (`lane/team-uia`) — `include/autogui/uia.hpp`, `src/uia.cpp`, `tests/test_uia.cpp`:
   - Cross-platform `UiNode`, `UiSelector` (Exact/Contains/Prefix), password redaction (`visible_value`), UTF-8 safe `cap_name`, atomic `CancelToken` (`Pending -> Acting | Cancelled`), and `#ifdef _WIN32` COM MTA worker engine.
2. **Vision/FFT Engineer** (`lane/team-fft`) — `include/autogui/fft_locate.hpp`, `src/fft_locate.cpp`, `tests/test_fft_locate.cpp`:
   - Zero-dependency Radix-2 Cooley-Tukey 1D/2D FFT (`fft_1d`, `fft_2d`), O(1) `IntegralImage`, FFT NCC candidate filtering + exact spatial `direct_ncc` verification, and flat-template RMSE fallback.
3. **MCP Toolchain Engineer** (`lane/team-mcp-session`) — `include/autogui/action_log.hpp`, `src/action_log.cpp`, `include/autogui/mcp_session.hpp`, `src/mcp_session.cpp`, `tests/test_mcp_session.cpp`:
   - Daily JSONL `ActionLogger` with strict sensitive-text redaction and 30-day pruning; `McpSession` with single-use 60s `CaptureProof`, RAII `DepthGuard`, `OverlayNotice`, `ScreensaverLease`, `StopLatch` gating, forbidden `Ctrl+Alt+F12` synthesis block, and 8-step `run` batching.
4. **Adversarial C++20 Reviewer** (`lane/review-fixes`) — Zero-context 5-lens audit & patch gate:
   - Mathematically proved `fft_locate` valid correlation has zero circular wrap-around.
   - Resolved `C-1` (`worker.detach()` before timeout throw in `UiAutomation::snapshot`), `C-2` (balanced JSON object check preventing JSONL injection in `action_log`), `C-3` (RAII overlay cleanup & catch-all logging in `McpSession::call_tool`), `C-4` (`handle_drag` coordinate bounds validation), `C-5` (`"$last"` capture_id substitution in `handle_run`), `C-6` (depth-1 lexical JSON scanner preventing string-value key spoofing), `I-1` (explicit `FeatureDisabled` for unimplemented live Win32 `act`/`set_value`), `I-2` (`int64_t` overflow-safe `rects_overlap`), and `I-4` (regression tests).

## Verification Matrix
- **Debug Build & CTest**: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DAUTOGUI_BUILD_TESTS=ON && cmake --build build && ctest --test-dir build --output-on-failure` → `PASS` (36/36 targets, 0 warnings, 7/7 CTest suites)
- **ASan + UBSan Build & CTest**: `cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DAUTOGUI_BUILD_TESTS=ON -DAUTOGUI_ENABLE_SANITIZERS=ON && cmake --build build-asan && ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ctest --test-dir build-asan --output-on-failure` → `PASS` (7/7 suites, 0 leaks, 0 UB)
- **Windows MSVC / Live Win32 Execution**: `NOT_RUN` (Linux GCC 12.2 environment; Win32/COM paths gated under `#ifdef _WIN32` and link `user32 gdi32 ole32 oleaut32`)
