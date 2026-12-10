# Historical regressions

The inventory covers the 35 commits reachable from `v0.5.1` (`d4b5f3f`) and the separate original SDK source history at `origin/feat/agents-team-cpp20` (`5f41039`). Together these were 58 commits in the inspected refs. Published code available only as a binary, closed external incidents, and unrecorded fixes cannot be reconstructed from these refs.

The two new CTest targets use fixed finite generators. The C++ target routes the actual native dispatchers to a fake input backend and links the shipped SDK archive. It substitutes a synthetic target and a denial for the shared foreground activation call. The Python target runs the actual MCP executable in a temporary profile with a bounded process timeout. Its screensaver cases pass a closed lease to the helper. These are regression tests over the specified domains.

| History | Fixed behavior | Coverage |
| --- | --- | --- |
| `dc6dcbf` C-1 | A UI Automation timeout can leave a blocked worker behind and prevent it from acting after cancellation. | **PASS** `uia_deadline_can_abandon_a_blocked_worker`. Three deadlines exercise the current native worker with a blocked stand-in, then verify a replacement worker runs. The original archive's private COM `snapshot` worker has no injectable seam here. |
| `dc6dcbf` C-2 | A trailing fragment must not escape the SDK JSONL argument object. | **PASS** `sdk_review_regressions` for 18 object sizes with trailing tokens. The archived formatter still fails the broader guarantee that balanced malformed objects produce valid JSONL. See the counterexample below. |
| `dc6dcbf` C-3 | Legacy overlay state closes and the outcome is logged on exceptions or stop. | **PASS** `sdk_overlay_cleanup_runs_on_failure_or_stop` for a standard exception, a non-standard exception and a latched stop. The observed SDK overlay state is in memory. |
| `dc6dcbf` C-4/C-5/C-6 | SDK drag rejects out-of-range endpoints, `$last` resolves the current batch capture, and nested coordinates do not replace top-level values. | **PASS** `sdk_review_regressions` exercises the shipped archive with 18 drag/batch cases on a fake. It checks both error/event behavior and final fake cursor location. |
| `dc6dcbf` I-1 | Archived Win32 stubs should report `FeatureDisabled`. | **FAIL** against the shipped Windows archive with a synthetic non-window handle. Both methods returned `UnsupportedPlatform`. The retained SDK source shows a different Win32 branch. See the probe below. |
| `dc6dcbf` I-2 | Rectangle endpoints must stay correct at signed 32-bit limits. | **PASS** `intersection_respects_i32_boundaries` tests 900 combinations against current native clipping. The SDK matcher's private overlap function is outside that executable check. |
| `dc6dcbf` I-4 and `21aa7b5` | Regression coverage and review handoff. | Test and documentation changes. `21aa7b5` lists no separate I-3 defect. |
| `5f41039` | SDK MCP dispatch, native virtual keys and screensaver plumbing, automatic FFT strategy, and release flags. | `tests/sdk_cli_smoke.py`, `tests/sdk_consumer.cpp`, and the SDK CI job are existing executable coverage. This batch exercises linked SDK MCP dispatch and stop/key normalization. Live virtual-key/saver behavior and the old one-time release/toolchain workflow are outside these new properties. |
| `d090d6b`, `b633eb2`, `53103c0` | Installer distribution, matching Linux GCC 12 LTO linker and scoped CI triggers. | Existing `.github/workflows/sdk.yml` and `tests/verify-windows-installer.ps1` own the packaging/ABI checks. **NOT_RUN** in the two new local targets. Hosted trigger behavior is a workflow assertion rather than a product property. |
| `551713c` (#2) | Bounded/recoverable native framing, PNG geometry, encoded-pixel pointer mapping and single-use captures. | **PASS** 18 near-limit frames including EOF, 12 nesting/malformed/recovery sequences, and six capture widths with every axis boundary on fake input. The existing `png_and_geometry` suite verifies decoded pixel contents. |
| `2998929` (#3) | Preserve the parity catalog and route legacy/native requests with one usable capture proof. | **PASS** all 27 three-command readiness traces compare the public parity prefix. The native tests exercise both dispatchers, valid and invalid proof use, and 136 exact trajectory rows. Existing `parity_mcp` covers wider integration. |
| `34b4f17`, `1b83520` (#5) | Shared activation, stop guard coverage, click-through activity notice, safe action arguments, and screensaver recovery. | **PASS** 36 cross-route chord permutations with explicit negative cases, 12 BOM/settings/override traces, 130 nested/flattened redaction cases and 12 closed-lease helper durations. Actual notice painting, foreground acquisition and forced-process-exit recovery remain in the existing hosted desktop smoke tests. |
| `4560f24` (#5) | A valid Windows screensaver and timeout must exist before the live recovery test starts. | CI fixture correction. The local generated helper tests deliberately use closed leases. `screensaver_watchdog_smoke.py --live` exercises the platform fixture. |
| `9020c1f`, `2684ac4`, `234f38b` (#6) | Shared redaction, single recording per legacy/parity call, correct nesting depths, capture retirement, and retention of unrelated held buttons. | **PASS** all 30 mixed flattened batch shapes through length four plus nested and structured controls, six stale-target `get_window_state` attempts retiring the legacy proof before activation, and all seven nonempty held-button sets across four unrelated errors. The interim `2684ac4` blanket-release strategy was superseded by `234f38b`. |
| `5897628` (#8) | A stop releases owned input without another MCP request or waiting on that request. | **PASS** all seven nonempty button sets with a synthetic latch release and explicit synchronization, followed by the next-call backstop. Existing `parity_cua` additionally exercises release with an in-flight read-only call. Physical chord timing is covered by `desktop_safety_smoke.py` on a desktop runner. |
| `619cba1` (#8) | `key_down` uses the shared foreground activation helper before issuing input. | **PASS** five valid keys with an injected denial through the actual call path and zero fake input events. User32 acquiring focus on a real window is checked by the existing CUA desktop fixture. |

Commits adding tool definitions and features provide context for these fixes. Version-only release commits do not add separate regression cases. The Windows installer lifecycle and ZIP metadata require the corresponding package/CI checks.

## Shipped archive counterexamples

On Windows x64, the probe linked `windows-x86_64/libautogui.a` with SHA-256 `d878a2023444dbcf469c167dcbaab6349929a421f346c56ed70d7556b46c929d`. It used the distributed headers and MinGW GCC 12.2. The archive cannot be equated to any particular commit in the separate source history from this observation.

- `ActionLogger::format_entry("2026-12-06T00:00:00Z", 1, "screen_size", "{?}", false)` yielded an in-memory row containing `"args":{?}`. That fragment has balanced braces and is not valid JSON. This does not involve the newer native action-log serializer, which consumes parsed JSON values.
- `UiAutomation::act` and `UiAutomation::set_value` with `UINTPTR_MAX` as the handle and a synthetic, non-matching selector both raised `unsupported_platform` with `UI Automation is implemented on Windows only`. The archived Win32 branch in `dc6dcbf` advertises `feature_disabled` for these methods instead. No existing window was used.

## Reproduce the new suites

From a Windows Release build configured under `dist/history-native` with the SDK-compatible GCC 12 POSIX/MSVCRT compiler:

```powershell
cmake --build dist/history-native --parallel 4 --target historical_properties_test cppautogui-control
ctest --test-dir dist/history-native --output-on-failure -R '^(historical_properties|history_mcp_properties)$'
```

The local test run on the `v0.5.1` worktree passed both targets with exit code `0` on Windows 11 x64. CTest used Python 3.12.10 for the process cases. The generators are exhaustive over their listed bounded inputs and have no random seed. These results do not run the installer or hosted workflow, prove an unbounded property, or exercise the real input desktop.
