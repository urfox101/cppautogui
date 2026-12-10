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

The formulas describe source-level arithmetic and abstract state transitions. A proof of Windows, the compiled SDK archive, or all native execution paths remains outside this verification. The separate [historical regressions inventory](../docs/historical-regressions.md) maps 58 commits to the new generated properties, existing checks, unresolved coverage, and two observations from the shipped archive.

## Local check commands

Use the SDK-compatible Windows Release configure command in the [build instructions](../README.md#build-the-installer), selecting `dist/measure-native` for the build directory. The C++ build pins the existing nlohmann/json header. The optional verifier uses the official PyPI Windows x64 wheel, SHA-256 `00e35b02632ed085ea8199fb230f6015e6fc40554a6680c097bd5f060e827431`.

```text
cmake --build dist/measure-native --parallel 6
ctest --test-dir dist/measure-native --output-on-failure -E '^cua_mcp$'
cmake --install dist/measure-native --prefix dist/verified-stage
```

Seventeen CTest targets ran and passed, including both new history targets. The staged executable also passed the CUA catalog, argument validation, read-only, and capture/zoom sections. The full `cua_mcp`, real desktop input, and Windows installer runs were `NOT_RUN` for this candidate. The sanitizer runtimes and clang-tidy were unavailable in the pinned toolchain. The [historical inventory](../docs/historical-regressions.md) distinguishes local fake and read-only evidence from live Windows and Linux checks.
