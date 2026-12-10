# Native MCP engineering verification

The baseline is `v0.5.1` at `d4b5f3f60835073dae6d3d417422221aa967a8f4`. The local candidate was built on Windows 11 x64 with GCC 12.2 POSIX/MSVCRT, CMake 4.4.2, Ninja 1.13.2, and Python 3.15.2. The benchmark host used a Ryzen 9 3900X.

## Performance

The exact locator stops once it has two matches that survive the existing overlap rule. A caller of the full-match API still receives the full set. The benchmark uses the same `locate_target` fixture, compiler, synthetic RGB pixels, and result assertions on both builds. Each case has two warm-ups and 15 timed samples. The timings include that in-process search and its fake capture but omit desktop and MCP transport latency.

| Synthetic workload | Baseline median / p95 (ms) | Candidate median / p95 (ms) |
| --- | ---: | ---: |
| 1920 × 1080 dense exact panel with multiple matches | 1154.25 / 1161.75 | 1.2335 / 1.3223 |
| 1920 × 1080 exact icon absent | 3.7460 / 3.8658 | 3.0627 / 3.3819 |
| 1920 × 1080 unique exact icon | 3.7663 / 4.0652 | 3.0443 / 3.1062 |
| 640 × 360 unique confidence match | 79.3388 / 79.7993 | 79.3232 / 79.8004 |

The dense exact case met the 100× target for both median and p95. The other workloads did not reach 100×. Logs for the local run are in `dist/locate-baseline.log` and `dist/locate-integrated.log`. To reproduce the paired comparison, use the candidate's `native/parity/tests/locate_test.cpp` fixture in both checkouts. Keep the production locator at the respective source revision. Build `parity_locate_test` in Release and run each executable with `--benchmark` in the same environment.

## Size and compatibility

The counter uses nonblank lines and LF-normalized file bytes in `native/**/*.cpp` and `native/**/*.hpp`, excluding test directories and files ending in `_test.cpp`. The integrated source is **14,629 lines and 628,407 bytes**, down from **14,676 lines and 689,483 bytes**. The 7,338-line target remains unmet. The generated tool-catalog template is 277 bytes and uses the existing JSON as its input. The two removed Python caches are generated files outside the source count.

The largest reductions are the shared WIC encoder, the shared strict argument visitor, and generation of the native catalog header. The local comparison accepted 3,193,403 bytes of identical WIC output, including both routes, scaled frames, STA operation, and error cases. The argument visitor was also checked against 1,518 generated rejected MCP requests. The catalog tests compare all 42 served tool definitions to their source catalogs. Scope includes native Windows interfaces and the existing SDK surface.

## Formal models and test evidence

Run the model checker in an isolated Python environment with `z3-solver==4.15.4.0` from [`requirements.txt`](requirements.txt).

```text
python -B verification/check_invariants.py
```

The result is JSON. A `PROVED` entry has satisfiable premises and an unsatisfiable negation. The 23 proved properties range over the domains in the script. The following inventory links those domains to their implementation and identifies where separate evidence is needed.

| Invariant | Scope and evidence |
| --- | --- |
| Encoded pixel coordinates land inside the captured source, fit the output type, and preserve identity at 1:1 scale | Integer model of `map_image_point` and `scale_axis` with positive validated dimensions. `png_and_geometry` and `historical_properties` exercise the C++ entry points. |
| Zoom maps an in-image rectangle into a nonempty bounded frame rectangle | Model of `check_zoom_rect` and `frame_rect`, including 64-bit intermediates. `parity_observe` and the staged CUA capture/zoom check exercise the implementation. |
| Clipping uses half-open intersections, and valid RGB row slices stay inside the buffer | Integer proofs for `intersect` and `crop` with the native capture-size bound. Historical properties cover 900 extreme rectangle pairs. |
| Exact matches have a stable raster order and identical cell sizes | The model proves the greedy overlap rule's 0/1/many result survives truncation at two, and that positive overlap implies neighboring cells on both axes. The exact-match tests compare against full enumeration. This proof covers the exact path and assumes valid RGB frame buffers. |
| The MCP endpoint requires initialization before tools are accepted | The endpoint transition implies readiness can only follow initialization. Historical RPC tests exercise accepted and rejected handshakes, nesting, framing limits and EOF recovery. |
| Per-connection references advance and captures cannot leave both routes live | Generation proofs exclude the explicit exhaustion error. The route model covers generation, replacement, consumption, and preservation. The historical tests exercise `VisualSession` invalidation on valid and invalid requests. Windows handle identity and display-topology behavior depend on the OS. |
| A batch issues a prefix of its steps and reports the first failed index | The batch proof models iteration counts, the appended failure result, and `stopped_at`. Historical tests cover argument precedence, capture aliases, and recording depth. Batch result allocation and cancellation timing are external to the count model. |
| The reserved chord and a tripped stop block new held keys | The held-key model uses the canonical validation policy and the eight-key cap. Tests cover chord permutations, aliases, and synthetic stop during an active read-only call. Scheduler and desktop latency remain external premises. |
| Failed backend releases preserve already-recorded holds | `key_up` and `release_inputs` now share the configured native release operations with the watcher. A failing fake backend reproduced the loss on the baseline for both tools and three keys. The same six cases verify retention, error reporting, and eventual retry after the fix. |
| `CancelToken` cannot grant exclusive UIA action and cancellation to both callers | The proof models each atomic compare-exchange at its linearization point and covers either order. Historical tests exercise a blocked worker and replacement. An in-flight COM mutation still depends on its provider. |
| Screensaver recovery keeps the journal if required restore readback fails | Boolean model of `Context::restore` and closed-lease tests. Forced process exit and real settings are covered by the existing Windows CI workflow. |
| Protected text contributes its length to logged arguments | Noninterference model for equal-length valid text at schema-declared protected fields. Regression tests exercise nested and flattened redaction. Screen images can contain any visible text. |

### Counterexamples

- A capture at origin `INT32_MAX` with extent `1` has a valid last pixel and an exclusive end of `2,147,483,648`. The geometry proofs therefore use a 64-bit endpoint and a 32-bit pixel coordinate.
- `v0.5.1` could report key-up success when the backend rejected the release and erase the hold. The fake-backend regression and the SMT model agree on the failing trace. The candidate propagates the error and retains the hold.
- If a press delivers input before reporting an error and the backend also rejects the compensating release, the press can leave an unrecorded hold. The model exhibits this existing two-failure path. The repaired retry policy covers recorded holds.

### Round 2 (`verify/invariants-round2`)

Round 2 adds 43 PROVED checks, 7 COUNTEREXAMPLE entries and 2 FINDING entries to `check_invariants.py` (the checker now reports 66 PROVED, 10 COUNTEREXAMPLE, 2 FINDING, 0 FAIL). Limits are read from the C++ and JSON sources by `const()`/`literal()`, so a changed constant changes the model. Groups: `pipeline_arithmetic`, `template_statistics`, `fft_tiling`, `png_and_base64`, `redaction_and_protocol`, `state_machines`, `decode_and_allocation`, `catalog_lint`.

| Invariant | Source | Status |
| --- | --- | --- |
| Legacy and parity image sizes agree; height in [1, source] | `capture.cpp` capture_geometry, `png_encoder.hpp` | PROVED |
| `scale_axis` int64 product never overflows; maps [0,image) into [0,desktop) | `pointer_tools.cpp` 294-304 | PROVED |
| `scale_axis` clamps very negative results to +INT32_MAX | same | Refuted in model, unreachable: `CaptureProof::point` (`session.cpp:120`) checks 0 <= x < image first. `repro/invariant_probes.cpp` probe 1 shows the value 2147483647 |
| `drag_path` lerp has no overflow and stays between endpoints; `floor_div`; `luma` | `pointer_tools.cpp`, `locate_tools.cpp` | PROVED |
| Legacy scroll bound 17895697 is the largest detent count whose x120 fits int32 | `tools.json` | PROVED |
| Variance numerator `sq*n - sum^2` exact mod 2^64 below the 4 MP cap; flat error; prefix sums; workload product | `locate_tools.cpp` | PROVED (workload premise: haystack <= `max_capture_pixels`); an uncapped window of about 33.7 M pixels would wrap |
| FFT tile side >= needle, steps >= 1, columns covered exactly once, exact-scan reads in bounds | `locate_tools.cpp` 232-293, 566-589 | PROVED (`next_pow2` assumed >= n; probe 4 checks 0..70000) |
| base64 encode/decode bounds, PNG chunk walk, `trim_large` cut, `type_chunks` progress | `wic_png.cpp`, `image_file.cpp`, `cua_recording.cpp`, `pointer_tools.cpp` | PROVED |
| UTF-8 lead-byte count equals scalar count for well-formed text | `argument_redaction.cpp` | PROVED |
| stdio framing accepts exactly lines <= 1 MiB; nesting admits 65 container levels | `main.cpp` | PROVED; `repro/mcp_framing.py` agrees. The 65 is `depth > 64` with a 0-based depth, possibly intended as 64 |
| ActionNotice `active_` cannot underflow; deadline fits; DPI MulDiv in range | `action_notice.cpp` | PROVED (premise dpi <= INT32_MAX) |
| Stop watcher releases any hold pressed after a clear stop check | `cua_input.cpp`, `stop_release_watcher.hpp` | PROVED with the ledger lock; the lockless variant is a counterexample (not the code) |
| Lock graph is acyclic (ledger -> backend input, UIA channel -> reply) | several | PROVED by ranking; backend never touches the ledger (source scan) |

#### Round 2 counterexamples confirmed against the code

- **Nested legacy `run` multiplies the 8-step cap.** `run` is in its own step enum and may nest to depth 4, so one request executes 1+8+64+512+4096 dispatches. `python verification/repro/run_amplification.py` (109,109-byte request) executed 4681 tool calls (`{'screen_size': 4096, 'run': 585}`) with `isError=False`. The parity route forbids nesting.
- **A non-UTF-8 error message kills the server.** `os_error_text` (`locate_tools.cpp` ~425) uses `FormatMessageA`, so the text is in the ANSI code page. `serve()` calls `response->dump()` outside any `try`, and nlohmann throws type_error 316. `python verification/repro/locate_acp_error_kills_server.py` on this CP950 machine: the control returns replies [1,2,3] and exit 0; `locate` with a nonexistent absolute template returns only [1], exit 1, stderr `invalid UTF-8 byte at index 4: 0xA8`. Only the `FormatMessageA` path was confirmed.
- **Template pixel cap runs after the decode.** `call_locate` decodes before `check_template_pixels`, and `decode_image_bytes` allocates `width*height*(4+3)` from IHDR. `python verification/repro/template_decode_cap.py`: a 35,069-byte PNG declaring 36,000,000 pixels is refused ("exceeds 4 megapixels") after peak working set grew from 8 MiB to 250 MiB.
- **A wrong `capture_id` consumes the proof on the parity route but not on the legacy route.** `python verification/repro/proof_wrong_id.py`: legacy leaves `has_capture_proof` true, parity sets it false. May be by design.

#### Observations, no failure

- `argument_redaction.cpp` special-cases `clipboard_write` key `value`, but the schema only declares `text`; the branch is dead.
- All other free-form string arguments are logged verbatim, clipped to 300 characters.
- Stop-chord aliases: `repro/stop_chord_aliases.cpp` enumerated 1152 spellings that normalise to the chord; the guard accepts all and agrees with the SDK (enumeration, not a proof).

Not examined: status tools, window and UI wait loops, clipboard tools, the UIA worker beyond reading, the screensaver journal beyond round 1, and `resize_triangle` weight sums (only tested, probe 3). `libautogui.a` is precompiled and its behaviour is an assumption wherever named above.

The formulas describe source-level arithmetic and abstract state transitions. A proof of Windows, the compiled SDK archive, or all native execution paths remains outside this verification. The separate [historical regressions inventory](../docs/historical-regressions.md) maps 58 commits to the new generated properties, existing checks, unresolved coverage, and two observations from the shipped archive.

## Local check commands

Use the SDK-compatible Windows Release configure command in the [build instructions](../README.md#build-the-installer), selecting `dist/measure-native` for the build directory. The C++ build pins the existing nlohmann/json header. The optional verifier uses the official PyPI Windows x64 wheel, SHA-256 `00e35b02632ed085ea8199fb230f6015e6fc40554a6680c097bd5f060e827431`.

```text
cmake --build dist/measure-native --parallel 6
ctest --test-dir dist/measure-native --output-on-failure -E '^cua_mcp$'
cmake --install dist/measure-native --prefix dist/verified-stage
```

Seventeen CTest targets ran and passed, including both new history targets. The staged executable also passed the CUA catalog, argument validation, read-only, and capture/zoom sections. The full `cua_mcp`, real desktop input, and Windows installer runs were `NOT_RUN` for this candidate. The sanitizer runtimes and clang-tidy were unavailable in the pinned toolchain. The [historical inventory](../docs/historical-regressions.md) distinguishes local fake and read-only evidence from live Windows and Linux checks.
