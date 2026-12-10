"""Check arithmetic and transition models for the native Windows MCP server."""

import json
import pathlib
import re

from z3 import (
    And, BitVec, BitVecVal, Bool, BVMulNoOverflow, BVMulNoUnderflow, Concat, Distinct, Extract,
    Function, If, Implies, Int, Ints, IntSort, IntToStr, Length, Not, Or, SignExt, Solver,
    Strings, UDiv, UGE, UGT, ULE, ULT, URem, ZeroExt, get_version_string, sat, unsat,
)


INT32_MIN = -(1 << 31)
INT32_MAX = (1 << 31) - 1
INT64_MAX = (1 << 63) - 1
MAX_CAPTURE_PIXELS = 16_777_216
MAX_BATCH_STEPS = 8
MAX_HELD_KEYS = 8


class Checks:
    def __init__(self):
        self.results = []

    def prove(self, name, premises, conclusion):
        solver = Solver()
        solver.set(timeout=5_000)
        solver.add(*premises)
        feasible = solver.check()
        if feasible != sat:
            self.results.append({"name": name, "status": "FAIL", "premises": str(feasible)})
            return
        solver.add(Not(conclusion))
        result = solver.check()
        entry = {"name": name, "status": "PROVED" if result == unsat else "FAIL"}
        if result == sat:
            entry["witness"] = str(solver.model())
        elif result != unsat:
            entry["solver"] = solver.reason_unknown()
        self.results.append(entry)

    def counterexample(self, name, conditions, witness):
        solver = Solver()
        solver.set(timeout=5_000)
        solver.add(*conditions)
        result = solver.check()
        entry = {"name": name, "status": "COUNTEREXAMPLE" if result == sat else "FAIL"}
        if result == sat:
            model = solver.model()
            entry["witness"] = {
                key: str(model.eval(value, model_completion=True)) for key, value in witness.items()
            }
        else:
            entry["solver"] = str(result)
        self.results.append(entry)

    def exists(self, name, conditions, witness):
        """Satisfiability claim (for example: an acyclic ranking exists)."""
        solver = Solver()
        solver.set(timeout=5_000)
        solver.add(*conditions)
        result = solver.check()
        entry = {"name": name, "status": "PROVED" if result == sat else "FAIL"}
        if result == sat:
            model = solver.model()
            entry["witness"] = {key: str(model.eval(value, model_completion=True))
                                for key, value in witness.items()}
        self.results.append(entry)

    def fact(self, name, holds, detail, finding=False):
        """A static source/catalog fact. `finding` marks an observation, not a pass/fail claim."""
        status = "FINDING" if finding else ("PROVED" if holds else "FAIL")
        if finding and not holds:
            status = "FAIL"
        self.results.append({"name": name, "status": status, "detail": detail})


def capture_geometry(checks):
    # native/capture.cpp map_image_point and native/parity/pointer_tools.cpp scale_axis.
    source, image, index, origin = Ints("source image index origin")
    dimensions = (source > 0, source <= INT32_MAX, image > 0, image <= source)
    axis = (*dimensions, index >= 0, index < image)
    center = 2 * index + 1
    divisor = 2 * image
    num = center * source
    checks.prove("pixel-center numerator is in range", axis, And(num >= 0, num < divisor * source))
    checks.prove("pixel-center multiply fits int64", axis, num <= INT64_MAX)

    # For nonnegative integers C++ / gives the unique Euclidean quotient.
    offset, remainder = Ints("offset remainder")
    quotient = (*axis, num >= 0, num < divisor * source, num == divisor * offset + remainder,
                remainder >= 0, remainder < divisor)
    checks.prove("pixel-center quotient stays in source", quotient, And(offset >= 0, offset < source))
    checks.prove("valid inclusive origin keeps translated pixel in int32",
                 (origin >= INT32_MIN, origin <= INT32_MAX, source > 0, source <= INT32_MAX,
                  origin + source - 1 <= INT32_MAX, offset >= 0, offset < source),
                 And(origin + offset >= INT32_MIN, origin + offset <= INT32_MAX))
    checks.prove("1:1 pixel-center scaling is identity",
                 (*axis, source == image), And(num >= divisor * index, num < divisor * (index + 1)))
    checks.counterexample("a valid capture can have an unrepresentable exclusive end",
                          (origin == INT32_MAX, source == 1, origin + source - 1 <= INT32_MAX,
                           origin + source > INT32_MAX),
                          {"origin": origin, "length": source, "exclusive_end": origin + source})

    # native/parity/cua_observe.cpp check_zoom_rect and frame_rect. For a positive
    # dimension the floor/ceil results respect these bounds before the clamps.
    start, size, lo, hi = Ints("zoom_start zoom_size floor_start ceil_end")
    zoom = (*dimensions, start >= 0, size >= 1, start + size <= image)
    checks.prove("zoom floor and ceil numerators fit int64", zoom,
                 And(start * source >= 0, (start + size) * source + image - 1 <= INT64_MAX))
    checks.prove("zoom floor start is below the last exclusive pixel",
                 zoom, start * source < image * source)
    checks.prove("zoom floor quotient stays in the original frame",
                 (*zoom, start * source >= 0, start * source < image * source,
                  lo == start * source / image), And(lo >= 0, lo < source))
    checks.prove("zoom clamps order a nonempty interval in the frame",
                 (source > 0, source <= INT32_MAX, lo >= 0, lo < source, hi >= 0),
                 And(lo < If(hi >= source, source, If(hi > lo, hi, lo + 1)),
                     If(hi >= source, source, If(hi > lo, hi, lo + 1)) <= source))

    # native/parity/capture_tools.cpp intersect computes extents in int64.
    a, b, width_a, width_b, point = Ints("a b width_a width_b point")
    lo = If(a > b, a, b)
    hi = If(a + width_a < b + width_b, a + width_a, b + width_b)
    checks.prove("half-open intersection agrees with both input rectangles",
                 (width_a > 0, width_b > 0),
                 And(And(point >= lo, point < hi) ==
                     And(point >= a, point < a + width_a, point >= b, point < b + width_b),
                     Implies(hi > lo, And(hi - lo <= width_a, hi - lo <= width_b))))
    frame_w, frame_h, x, y, slice_width = Ints("frame_w frame_h x y slice_width")
    checks.prove("validated RGB crop rows stay in the allocated frame",
                 (frame_w > 0, frame_h > 0, frame_w * frame_h <= MAX_CAPTURE_PIXELS,
                  x >= 0, y >= 0, y < frame_h, slice_width > 0, x + slice_width <= frame_w),
                 And(3 * (y * frame_w + x) >= 0,
                     3 * (y * frame_w + x + slice_width) <= 3 * frame_w * frame_h,
                     3 * frame_w * frame_h <= INT32_MAX))


def exact_locator(checks):
    # locate_tools.cpp scan_exact and suppress_overlap. Retained matches are
    # irrevocable, and both scans visit equal-score hits in raster order.
    count = Int("retained_count")
    hit = Bool("exact_hit")
    overlaps_first = Bool("iou_over_threshold_against_first")
    overlaps_later = Bool("iou_over_threshold_against_later_kept_hit")
    added = And(hit, Or(count == 0, And(Not(overlaps_first), Or(count == 1, Not(overlaps_later)))))
    full_next = count + If(added, 1, 0)
    bounded = If(count < 2, count, 2)
    bounded_next = If(bounded == 2, 2,
                      bounded + If(And(hit, Or(bounded == 0, Not(overlaps_first))), 1, 0))
    checks.prove("bounded exact selection and full selection agree at the empty start",
                 (count == 0,), bounded == count)
    checks.prove("exact selection preserves the 0/1/many class at every prefix",
                 (count >= 0,), bounded_next == If(full_next < 2, full_next, 2))

    # Equal-width rectangles may have positive overlap only in adjacent cells.
    x, y, width = Ints("hit_x other_x cell_width")
    checks.prove("overlapping exact hits fall in neighboring suppression cells",
                 (width > 0, x >= 0, y >= x, y < x + width),
                 And(y / width >= x / width, y / width <= x / width + 1))


def protocol_and_proofs(checks):
    # native/main.cpp Endpoint. Check an inductive invariant over the recognized
    # initialize and notifications/initialized transitions.
    initialized = Bool("initialized")
    ready = Bool("ready")
    accepts_init = Bool("accepted_initialize_request")
    notice = Bool("initialized_notification")
    next_initialized = Or(initialized, accepts_init)
    next_ready = Or(ready, And(initialized, notice))
    checks.prove("ready implies initialize on every protocol transition",
                 (Implies(ready, initialized),), Implies(next_ready, next_initialized))

    # native/parity/session.cpp next_generation excludes the sole unsigned wrap.
    counter = BitVec("generation", 64)
    checks.prove("reference generations strictly increase before exhaustion",
                 (counter != (1 << 64) - 1,), UGT(counter + 1, counter))

    # native/visual_session.cpp settle_proofs clears the other route before a
    # new capture; accepting input consumes its own route's proof.
    legacy, parity = Bool("legacy_capture_live"), Bool("parity_capture_live")
    op = Int("capture_transition")
    next_legacy = If(op == 1, True, If(Or(op == 2, op == 3, op == 4), False, legacy))
    next_parity = If(op == 2, True, If(Or(op == 1, op == 3, op == 4), False, parity))
    checks.prove("capture creation, consumption or preservation never creates two live proofs",
                 (Not(And(legacy, parity)), op >= 0, op <= 4), Not(And(next_legacy, next_parity)))

    # native/parity/batch_tools.cpp adds one result per attempted step and
    # increments completed only on success. The failure flag ends the loop.
    steps, attempted, completed = Ints("steps attempted completed")
    succeeded = Bool("step_success")
    next_completed = completed + If(succeeded, 1, 0)
    result_count = attempted + 1
    stopped_at = If(succeeded, -1, attempted)  # -1 models the JSON null sentinel.
    checks.prove("batch counts are bounded and the first failure is recorded at its index",
                 (steps >= 1, steps <= MAX_BATCH_STEPS, attempted >= 0, attempted < steps,
                  completed == attempted),
                 And(next_completed <= result_count, result_count <= steps,
                     Implies(Not(succeeded), And(next_completed == stopped_at,
                                                 stopped_at == result_count - 1))))

    # argument_redaction.cpp uses only the UTF-8 scalar count for protected
    # text fields. The model concerns parsed, valid text, not image contents.
    first_secret, second_secret = Strings("first_secret second_secret")
    first_logged = Concat("[", IntToStr(Length(first_secret)), " chars]")
    second_logged = Concat("[", IntToStr(Length(second_secret)), " chars]")
    checks.prove("equal-length protected text has identical logged metadata",
                 (Length(first_secret) == Length(second_secret), first_secret != second_secret),
                 first_logged == second_logged)


def native_state(checks):
    # Native HeldInputLedger paths and configured backend releases.
    held = Bool("hold_recorded")
    release_ok = Bool("backend_release_succeeded")
    next_held = And(held, Not(release_ok))
    checks.prove("native explicit key-up retains failed releases for retry", (held,),
                 And(Implies(Not(release_ok), next_held), Implies(release_ok, Not(next_held))))
    # v0.5.1 KeyHold destructor suppresses the backend exception. The same
    # trace is driven through Session::call by parity_cua's failing-backend test.
    destructor_swallows = Bool("key_hold_destructor_swallows_error")
    normal_return = Or(release_ok, destructor_swallows)
    reported = And(held, normal_return)
    legacy_held = And(held, Not(normal_return))
    checks.counterexample("v0.5.1 can report key-up success and lose a failed hold",
                          (held, Not(release_ok), destructor_swallows, reported, Not(legacy_held)),
                          {"held_before": held, "backend_ok": release_ok,
                           "reported_success": reported, "held_after": legacy_held})

    # A press that throws after injecting can still leave a key physically
    # down if the compensating release also throws before it is ever recorded.
    sent = Bool("press_sent_down")
    press_returned = Bool("press_returned_normally")
    compensation_ok = Bool("compensation_release_succeeded")
    key_still_down = And(sent, Not(And(Not(press_returned), compensation_ok)))
    checks.counterexample("a failed press and a failed compensation can leave an untracked key",
                          (sent, Not(press_returned), Not(compensation_ok), key_still_down),
                          {"press_delivered": sent, "press_returned": press_returned,
                           "compensating_release_ok": compensation_ok, "ledger_entry": press_returned,
                           "key_still_down": key_still_down})

    keys = Int("number_of_held_keys")
    valid_press = Bool("new_key_valid_and_distinct")
    stopped = Bool("stop_latch_tripped")
    completes_chord = Bool("completes_ctrl_alt_f12")
    press = And(valid_press, Not(stopped), keys < MAX_HELD_KEYS, Not(completes_chord))
    checks.prove("held-key transitions respect the cap and reject the reserved chord and stop",
                 (keys >= 0, keys <= MAX_HELD_KEYS),
                 And(keys + If(press, 1, 0) <= MAX_HELD_KEYS,
                     Implies(Or(stopped, completes_chord), Not(press))))

    # include/autogui/uia.hpp CancelToken: atomic CAS is linearizable. A
    # successful first CAS leaves Pending and prevents the second from winning.
    pending, acting, cancelled = 0, 1, 2
    state = Int("cancel_token_state")
    state_after_cancel = If(state == pending, cancelled, state)
    state_after_act = If(state == pending, acting, state)
    cancel_then_act_both_win = And(state == pending, state_after_cancel == pending)
    act_then_cancel_both_win = And(state == pending, state_after_act == pending)
    checks.prove("UIA cancel and act cannot both win either linearized ordering",
                 (Or(state == pending, state == acting, state == cancelled),),
                 Not(Or(cancel_then_act_both_win, act_then_cancel_both_win)))

    # screensaver_tools.cpp Context::restore deletes an owned journal only
    # after either readback succeeds or the original state is already active.
    original_on = Bool("screensaver_originally_enabled")
    active = Bool("screensaver_now_active")
    readback = Bool("screensaver_restore_readback_enabled")
    needs_restore = And(original_on, Not(active))
    remove_journal = Or(Not(needs_restore), readback)
    checks.prove("screensaver restore preserves a journal on failed required readback",
                 (original_on, Not(active), Not(readback)), Not(remove_journal))


ROOT = pathlib.Path(__file__).resolve().parent.parent
UINT32_MAX = (1 << 32) - 1
UINT64_MOD = 1 << 64


def source_text(relative):
    return (ROOT / relative).read_text(encoding="utf-8")


def const(relative, name):
    """Evaluate `constexpr ... NAME = <integer expression>;` or `NAME{<expr>};` in a C++ file.

    The round-2 models take their limits from the sources instead of retyping them, so a
    changed constant changes the model (or breaks the match and fails loudly).
    """
    pattern = (r"(?:constexpr|const)\s+[\w:<>, ]+?\s+" + re.escape(name) +
               r"\s*(?:=|\{)\s*([^;{}]+?)\s*[;}]")
    match = re.search(pattern, source_text(relative))
    if not match:
        raise LookupError(f"{name} not found in {relative}")
    expression = re.sub(r"(?<=\d)[uUlL]+", "", match.group(1).replace("'", ""))
    if not re.fullmatch(r"[\d\s*+()-]+", expression):
        raise ValueError(f"{name} in {relative} is not a plain integer expression: {expression}")
    return int(eval(expression, {"__builtins__": {}}))  # noqa: S307 - digits and + - * only


def literal(relative, regex):
    """The single integer captured by `regex` in a C++ file (for non-constexpr literals)."""
    found = re.findall(regex, source_text(relative))
    if len(found) != 1:
        raise LookupError(f"{regex!r} matched {len(found)} times in {relative}")
    return int(found[0])


def pipeline_arithmetic(checks):
    """Round 2: integer widths in the capture, scale, locate and framing paths."""
    pixel_cap = const("native/capture.cpp", "max_capture_pixels")
    assert pixel_cap == const("native/parity/capture_tools.cpp", "max_capture_pixels")
    min_width = const("native/capture.cpp", "min_resize_width")
    max_width = const("native/capture.cpp", "max_resize_width")

    # native/capture.cpp capture_geometry lines 63-68 and native/parity/png_encoder.hpp
    # agent_image_size lines 25-31. All operands are non-negative, so C++ unsigned division
    # is z3's floor division.
    width, height, limit = Ints("w h max_width")
    frame = (width >= 1, height >= 1, width * height <= pixel_cap, limit >= min_width,
             limit <= max_width)
    legacy_w = If(width < limit, width, limit)                  # std::min(width, max_width)
    legacy_raw = (height * legacy_w + width / 2) / width
    legacy_h = If(legacy_raw < 1, 1, legacy_raw)                # std::max<uint64_t>(1, ...)
    checks.prove("legacy image height is in [1, source height] and width never grows",
                 frame, And(legacy_h >= 1, legacy_h <= height, legacy_w >= 1, legacy_w <= width,
                            legacy_w <= INT32_MAX, legacy_h <= INT32_MAX))
    parity_raw = (height * limit + width / 2) / width
    parity_h = If(parity_raw < 1, 1, parity_raw)
    checks.prove("legacy and parity PNG sizes agree for every frame and max_width",
                 frame, And(If(width <= limit, width, limit) == legacy_w,
                            If(width <= limit, height, parity_h) == legacy_h))
    checks.prove("without max_width the encoded size is the frame size on both routes",
                 (width >= 1, height >= 1, width * height <= pixel_cap),
                 (height * width + width / 2) / width == height)

    # native/parity/pointer_tools.cpp scale_axis lines 294-304, with C++ semantics: int32
    # operands, int64 products, truncating division (z3 BV "/" is signed division).
    v, image, desktop = BitVec("v", 32), BitVec("image", 32), BitVec("desktop", 32)
    v64, image64, desktop64 = SignExt(32, v), SignExt(32, image), SignExt(32, desktop)
    centre = 2 * v64 + 1
    product_ok = And(BVMulNoOverflow(centre, desktop64, True),
                     BVMulNoUnderflow(centre, desktop64))
    mapped = (centre * desktop64) / (2 * image64)
    checks.prove("scale_axis int64 product cannot overflow for any int32 v, image > 0, desktop",
                 (image > 0,), product_ok)
    clamped = If(Or(mapped > INT32_MAX, mapped < INT32_MIN), BitVecVal(INT32_MAX, 32),
                 Extract(31, 0, mapped))
    scaled = If(Or(image == desktop, image <= 0), v, clamped)
    # In-range claim in exact integers: for v >= 0 every operand is non-negative, so C++ truncation
    # equals floor, and the product-overflow proof above shows int64 equals this exact value.
    iv, ii, idesk = Ints("iv iimage idesktop")
    exact = ((2 * iv + 1) * idesk) / (2 * ii)
    checks.prove("scale_axis maps [0, image) into [0, desktop) for every int32 triple (no clamp reached)",
                 (ii > 0, idesk > 0, idesk <= INT32_MAX, iv >= 0, iv < ii),
                 And(exact >= 0, exact < idesk, exact <= INT32_MAX))
    checks.counterexample("scale_axis clamps a negative overflow to +INT32_MAX (sign flip)",
                          (image == 1, desktop == INT32_MAX, v < 0, scaled == INT32_MAX,
                           centre * desktop64 < 0),
                          {"v": v, "image": image, "desktop": desktop, "scale_axis": scaled})
    # CaptureProof::point (session.cpp:120) only reaches scale_axis after contains() has
    # established 0 <= x < image.width, which is exactly the proved domain above.
    left, offset = Ints("region_left scaled_offset")
    checks.prove("proof point sum region.left + scaled offset is exact in int64",
                 (left >= INT32_MIN, left <= INT32_MAX, offset >= 0, offset <= INT32_MAX),
                 And(left + offset >= -(1 << 63), left + offset <= INT64_MAX))

    # native/parity/pointer_tools.cpp drag_path lines 384-396; the only call site passes 3.
    steps_literal = literal("native/parity/pointer_tools.cpp", r"drag_path\(from, to, (\d+)\)")
    a, b, i, steps = (BitVec(n, 64) for n in ("a", "b", "i", "steps"))
    lerp = a + ((b - a) * i) / steps                              # signed truncating division
    lo = If(a < b, a, b)
    hi = If(a < b, b, a)
    in_int32 = And(a >= INT32_MIN, a <= INT32_MAX, b >= INT32_MIN, b <= INT32_MAX)
    grid = (in_int32, steps >= 1, steps <= INT32_MAX, i >= 1, i <= steps)
    checks.prove("drag_path interpolation never overflows int64 for any int32 endpoints and steps",
                 grid, And(BVMulNoOverflow(b - a, i, True), BVMulNoUnderflow(b - a, i)))
    ia, ib, ii2, isteps = Ints("ia ib ii isteps")
    span = ib - ia
    igrid = (ia >= INT32_MIN, ia <= INT32_MAX, ib >= INT32_MIN, ib <= INT32_MAX, isteps >= 1,
             ii2 >= 1, ii2 <= isteps, isteps == steps_literal)
    # C++ truncation: toward zero, so a negative span uses -((-span*i)/steps).
    checks.prove("drag_path interpolation stays between its endpoints for an ascending span",
                 (*igrid, span >= 0), And(ia + (span * ii2) / isteps >= ia,
                                          ia + (span * ii2) / isteps <= ib))
    checks.prove("drag_path interpolation stays between its endpoints for a descending span",
                 (*igrid, span < 0), And(ia - ((-span * ii2) / isteps) <= ia,
                                         ia - ((-span * ii2) / isteps) >= ib))

    # native/parity/locate_tools.cpp luma lines 44-49.
    block = re.search(r"luma\(const std::uint8_t\* p\).*?\n\}", source_text(
        "native/parity/locate_tools.cpp"), re.S).group(0)
    weights = [int(x) for x in re.findall(r"\*\s*(\d+)U", block)]
    divisor = int(re.search(r"/\s*(\d+)U", block).group(1))
    r, g, bl = Ints("r g b")
    checks.prove("luma weights sum to the divisor, so the uint8 result cannot truncate",
                 (r >= 0, r <= 255, g >= 0, g <= 255, bl >= 0, bl <= 255, len(weights) == 3),
                 And(sum(weights) == divisor,
                     (r * weights[0] + g * weights[1] + bl * weights[2]) / divisor <= 255))

    # native/parity/locate_tools.cpp floor_div lines 413-418; the divisor is a needle side > 0.
    fa, fb = Ints("fa fb")
    trunc = If(fa >= 0, fa / fb, -((-fa) / fb))     # C++ division truncates toward zero
    rem = fa - trunc * fb
    adjusted = If(And(rem != 0, fa < 0), trunc - 1, trunc)
    checks.prove("floor_div is floor division for every int32 dividend and positive divisor",
                 (fb > 0, fa >= INT32_MIN, fa <= INT32_MAX),
                 And(adjusted * fb <= fa, fa < adjusted * fb + fb))

    # native/tools.json scroll bounds: the catalog value must be floor(INT32_MAX / 120) so that a
    # detent count times WHEEL_DELTA stays int32. (The SDK that scales it is precompiled; the
    # factor 120 is the Win32 WHEEL_DELTA and is an assumption of this check.)
    scroll = next(t for t in json.loads(source_text("native/tools.json")) if t["name"] == "scroll")
    bound = scroll["inputSchema"]["properties"]["dy"]["maximum"]
    detents = Int("detents")
    checks.prove("legacy scroll catalog bound is the largest detent count whose x120 product fits int32",
                 (bound == scroll["inputSchema"]["properties"]["dx"]["maximum"],
                  bound == -scroll["inputSchema"]["properties"]["dy"]["minimum"]),
                 And(bound * 120 <= INT32_MAX, (bound + 1) * 120 > INT32_MAX,
                     Implies(And(detents >= -bound, detents <= bound),
                             And(detents * 120 >= INT32_MIN, detents * 120 <= INT32_MAX))))


def template_statistics(checks):
    """Unsigned 64-bit window statistics of native/parity/locate_tools.cpp."""
    cap = const("native/parity/locate_tools.hpp", "kMaxTemplatePixels")
    count, s, q, v = Ints("count window_sum window_square_sum constant_channel")
    M = UINT64_MOD
    # s = sum h and q = sum h^2 over `count` byte-valued samples. For any such window
    # h*h <= 255*h (q <= 255 s), h <= 255 (s <= 255 count), and Cauchy-Schwarz (s^2 <= count q).
    window = (count >= 1, count <= cap, s >= 0, s <= 255 * count, q >= s, q <= 255 * s,
              s * s <= count * q)
    true_numerator = count * q - s * s
    wrapped = ((count * q) % M - (s * s) % M) % M   # what uint64 `square_sum * count - sum * sum` yields
    checks.prove("score_at / fft patch variance numerator is exact modulo 2^64 and below 2^64",
                 window, And(true_numerator >= 0, true_numerator < M, wrapped == true_numerator))
    flat = q + count * v * v - 2 * v * s
    checks.prove("flat template squared error q + n*v^2 - 2*v*s is non-negative with no uint64 wrap",
                 (*window, v >= 0, v <= 255),
                 And(flat >= 0, q + count * v * v < M, 2 * v * s < M))
    half = Int("white_pixels")  # a window of `half` white and `half` black pixels
    checks.counterexample("an uncapped window of 33.7 M half-white pixels overflows the variance numerator",
                          (half >= 1, count == 2 * half, s == 255 * half, q == 255 * 255 * half,
                           count * q - s * s >= M),
                          {"count": count, "sum": s, "square_sum": q})
    # Prefix-sum cells accumulate over the whole haystack, which is a capture or display frame.
    haystack = Int("haystack_pixels")
    checks.prove("prefix-sum cells (sum of squares over a haystack) stay below 2^64",
                 (haystack >= 1, haystack <= UINT32_MAX), 255 * 255 * haystack < M)
    # kDirectWorkload comparison, locate_tools.cpp line 645: columns * rows * nw * nh * 3 in uint64.
    columns, rows, needle_pixels = Ints("columns rows needle_pixels")
    # A haystack is a capture frame, bounded by max_capture_pixels (a side bound alone is NOT enough:
    # 2^31 columns x 2^31 rows x 4.19M needle pixels overflows, but such a frame is refused earlier).
    checks.prove("locate workload product columns*rows*nw*nh*3 fits uint64",
                 (columns >= 1, rows >= 1, columns * rows <= MAX_CAPTURE_PIXELS,
                  needle_pixels >= 1, needle_pixels <= cap),
                 columns * rows * needle_pixels * 3 < M)


def fft_tiling(checks):
    """native/parity/locate_tools.cpp fft_candidates lines 232-293 and scan_exact 566-589."""
    hw, hh, nw, nh = Ints("hw hh nw nh")
    # autogui::next_pow2 is in the precompiled SDK; its contract (>= n, least power of two) is
    # checked on 0..70000 by verification/repro/invariant_probes.cpp probe 4. Only ">= n" is used.
    side0, hay_side = Ints("next_pow2_of_tile_request next_pow2_of_haystack")
    big_nd = If(2 * If(nw > nh, nw, nh) > 256, 2 * If(nw > nh, nw, nh), 256)
    shape = (hw >= 1, hh >= 1, nw >= 1, nh >= 1, nw <= hw, nh <= hh,
             side0 >= big_nd, hay_side >= If(hw > hh, hw, hh))
    side = If(side0 < hay_side, side0, hay_side)
    step_x, step_y = side - nw + 1, side - nh + 1
    checks.prove("FFT tile side is at least the needle, so both tile steps are positive",
                 shape, And(side >= nw, side >= nh, step_x >= 1, step_y >= 1))
    columns = hw - nw + 1
    x, k, offset = Ints("x tile_index offset_in_tile")
    start = k * step_x
    spans = If(step_x < columns - start, step_x, columns - start)
    cover = (*shape, x >= 0, x < columns, k >= 0, offset >= 0, offset < step_x,
             x == start + offset)  # the Euclidean decomposition of a column into (tile, offset)
    checks.prove("FFT tiles cover every column and never wrap inside the tile",
                 cover, And(start <= x, x < start + spans, start < columns,
                            spans >= 1, spans + nw - 1 <= side))
    other = Int("other_tile")
    other_start = other * step_x
    other_span = If(step_x < columns - other_start, step_x, columns - other_start)
    checks.prove("no column belongs to a second tile",
                 (*cover, other >= 0, other != k, other_start < columns),
                 Not(And(other_start <= x, x < other_start + other_span)))
    y, ox, ny, anchor_x, anchor_y, channels = Ints("y x ny anchor_x anchor_y channels")
    rows = hh - nh + 1
    scan = (hw >= 1, hh >= 1, nw >= 1, nh >= 1, nw <= hw, nh <= hh, y >= 0, y < rows,
            ox >= 0, ox < columns, anchor_x >= 0, anchor_x < nw, anchor_y >= 0, anchor_y < nh,
            ny >= 0, ny < nh, channels >= 1, channels <= 3)
    checks.prove("exact scan anchor probe stays inside the haystack",
                 scan, And((y + anchor_y) * hw + ox + anchor_x < hw * hh,
                           (y + anchor_y) * hw + ox + anchor_x >= 0))
    checks.prove("exact scan row comparison stays inside its haystack row",
                 scan, And((y + ny) * (hw * channels) + ox * channels + nw * channels
                           <= (y + ny + 1) * (hw * channels),
                           (y + ny + 1) * (hw * channels) <= hh * (hw * channels)))


def png_and_base64(checks):
    """Byte-level framing arithmetic of wic_png.cpp, image_file.cpp and cua_recording.cpp."""
    # native/wic_png.cpp parity_base64 lines 76-101.
    size, groups, tail = Ints("size groups tail")
    k = Int("group_index")
    checks.prove("base64 encoder reads data[i..i+2] only for complete groups; the tail reads stay in range",
                 (size >= 0, groups == size / 3, tail == size - 3 * groups, k >= 0, k < groups),
                 And(3 * k + 2 < size, tail >= 0, tail <= 2,
                     Implies(tail >= 1, 3 * groups < size),
                     Implies(tail == 2, 3 * groups + 1 < size),
                     Implies(tail == 1, Not(3 * groups + 1 < size)),
                     4 * groups + If(tail > 0, 4, 0) == (size + 2) / 3 * 4))
    # native/parity/cua_recording.cpp decode_base64 lines 138-160: bit accumulator invariant.
    bits = Int("bits")
    after_add = bits + 6
    nxt = If(after_add >= 8, after_add - 8, after_add)
    checks.prove("decode_base64 keeps 0 <= bits <= 7, so (buffer >> bits) & 0xFF reads inside 15 bits",
                 (bits >= 0, bits <= 7), And(nxt >= 0, nxt <= 7, nxt + 8 <= 15))
    chars, pushed, held = Ints("chars_without_padding bytes_pushed bits_held")
    checks.prove("decode_base64 emits floor(3n/4) bytes (its reserved capacity) once n % 4 != 1",
                 (chars >= 0, chars % 4 != 1, held == 6 * chars - 8 * pushed, held >= 0, held <= 7),
                 pushed == chars * 3 / 4)

    # native/parity/image_file.cpp validate_png_chunks lines 224-257.
    total, pos, length = Ints("png_size pos chunk_length")
    framing = (total >= 8, total <= const("native/parity/locate_tools.hpp", "kMaxTemplateBytes"),
               pos >= 8, pos < total, total - pos >= 12, length >= 0, length <= UINT32_MAX,
               length <= total - pos - 12)
    crc_at = pos + 8 + length
    checks.prove("PNG chunk walk reads type, body and CRC strictly inside the file and advances",
                 framing, And(pos + 4 + (length + 4) <= total, crc_at + 3 < total, crc_at + 4 > pos,
                              length + 4 <= UINT32_MAX))

    # native/parity/cua_recording.cpp trim_large lines 59-71.
    cap = const("native/parity/cua_recording.hpp", "kMaxRecordedStringBytes")
    text_size, cut = Ints("text_size cut")
    checks.prove("trim_large reads text[cut] inside the string and keeps at most the cap",
                 (text_size > cap, cut == cap),
                 And(cut < text_size, text_size - cut >= 1, cut <= cap))

    # native/parity/pointer_tools.cpp type_chunks lines 434-451, as an inductive loop invariant.
    count, end = Ints("scalars_in_chunk end")
    is_lead = Bool("byte_is_utf8_lead")
    brk = And(is_lead, count == 32)
    new_count = If(And(is_lead, Not(brk)), count + 1, count)
    new_end = If(brk, end, end + 1)
    checks.prove("type_chunks keeps chunks at most 32 scalars; a break needs 32 consumed bytes, so it advances",
                 (count >= 0, count <= 32, end >= count),
                 And(new_count <= 32, new_end >= new_count, Implies(brk, end >= 32)))


def redaction_and_protocol(checks):
    """UTF-8 counting used by redaction and the stdio framing of native/main.cpp."""
    # utf8_lead (argument_redaction.cpp:15): a byte is a lead unless it matches 10xxxxxx. RFC 3629
    # sequences have exactly one lead byte, so the "[n chars]" metadata counts scalar values.
    b = [BitVec(f"u{i}", 8) for i in range(4)]

    def cont(x):
        return (x & 0xC0) == 0x80

    def lead(x):
        return (x & 0xC0) != 0x80

    well_formed = {
        1: (b[0] & 0x80) == 0,
        2: And((b[0] & 0xE0) == 0xC0, UGE(b[0], 0xC2), cont(b[1])),
        3: And((b[0] & 0xF0) == 0xE0, cont(b[1]), cont(b[2])),
        4: And((b[0] & 0xF8) == 0xF0, ULE(b[0], 0xF4), cont(b[1]), cont(b[2]), cont(b[3])),
    }
    for width, shape in well_formed.items():
        counted = sum(If(lead(b[j]), 1, 0) for j in range(width))
        checks.prove(f"a well-formed {width}-byte UTF-8 scalar contains exactly one counted lead byte",
                     (shape,), counted == 1)

    # native/main.cpp serve() lines 82-101: getline(buffer, kMax + 2) and the size correction.
    # std::istream::getline stores at most capacity-1 characters, consumes a following delimiter,
    # and sets failbit when the buffer fills first. repro/mcp_framing.py confirms it black-box.
    k_max = const("include/autogui/mcp_server.hpp", "kMaxMessageBytes")
    extra = literal("native/main.cpp", r"kMaxMessageBytes \+ (\d+)\)")
    capacity = k_max + extra
    payload = Int("payload_bytes")
    newline = Bool("line_has_newline")
    stored = If(payload < capacity - 1, payload, capacity - 1)
    gcount = stored + If(And(newline, payload <= capacity - 1), 1, 0)
    failbit = payload > capacity - 1
    size = If(And(newline, gcount > 0), gcount - 1, gcount)  # `!eof && size > 0` then --size
    rejected = Or(failbit, size > k_max)
    checks.prove("stdio framing accepts exactly the lines of at most 1 MiB and never overruns the buffer",
                 (payload >= 0,), And(rejected == (payload > k_max), stored + 1 <= capacity))
    # native/main.cpp lines 28-31: nlohmann parse events report depth 0 for the outermost container.
    depth_limit = literal("native/main.cpp", r"depth > (\d+)\)")
    levels = Int("container_levels")
    checks.prove("the JSON nesting limit admits exactly depth_limit + 1 = 65 container levels",
                 (levels >= 1,), ((levels - 1) <= depth_limit) == (levels <= depth_limit + 1))

    # native/main.cpp serve() lines 96-98 call response->dump() outside any try block, and
    # nlohmann::json::dump() throws type_error 316 on invalid UTF-8.
    msg_valid = Bool("error_message_is_valid_utf8")
    dump_guarded = Bool("serve_dump_inside_try")
    survives = Or(msg_valid, dump_guarded)
    checks.counterexample("a non-UTF-8 error message (ANSI FormatMessageA text) terminates the server",
                          (Not(msg_valid), Not(dump_guarded), Not(survives)),
                          {"message_valid_utf8": msg_valid, "dump_guarded": dump_guarded,
                           "server_survives": survives})


def state_machines(checks):
    """Counters, proofs, locks and batch accounting of the session objects."""
    # native/action_notice.cpp: Worker::begin/end and Activity. Activity is non-copyable, is only
    # created by ActionNotice::begin, and holds a Worker* only when begin(enabled=true) counted it.
    active, live = Ints("active live_activities")
    counted = Bool("begin_enabled_and_worker_started")
    invariant = And(active == live, live >= 0)
    checks.prove("action notice begin() keeps active_ equal to the number of live activities",
                 (invariant,), And(active + If(counted, 1, 0) == live + If(counted, 1, 0),
                                   active + If(counted, 1, 0) >= 0))
    checks.prove("action notice end() is only reachable for a counted begin, so active_ cannot wrap",
                 (invariant, live >= 1), And(active - 1 == live - 1, active - 1 >= 0))
    linger = const("native/action_notice.cpp", "linger_ms")
    now = Int("tick")
    enabled_flag = Bool("enabled_")
    forever = (1 << 64) - 1
    deadline = If(enabled_flag, If(active > 0, forever, now + linger), 0)
    checks.prove("notice deadline fits ULONGLONG and is 'forever' exactly while an enabled activity is live",
                 (invariant, now >= 0, now < (1 << 63)),
                 And(deadline >= 0, deadline <= forever,
                     (deadline == forever) == And(enabled_flag, active > 0)))
    # native/action_notice.cpp layout() lines 160-166: MulDiv(dip, dpi, 96), dip <= 20.
    dip, dpi = Ints("dip dpi")
    checks.prove("DPI scaling MulDiv(dip, dpi, 96) cannot hit its -1 overflow result (premise dpi <= INT32_MAX)",
                 (dip >= 0, dip <= 20, dpi >= 1, dpi <= INT32_MAX),
                 And((dip * dpi + 48) / 96 >= 0, (dip * dpi + 48) / 96 <= INT32_MAX))

    # Stop watcher versus the stdio thread (cua_input.cpp:210-216, 321-337; stop_release_watcher.hpp
    # 38-62). Times are the linearization points of the atomic and lock operations.
    s_lock, s_check, s_press, s_unlock = Ints("stdio_lock stdio_check_stopped stdio_press stdio_unlock")
    t_trip, w_poll, w_lock, w_release, w_unlock = Ints(
        "stop_trips watcher_sees_tripped watcher_lock watcher_release watcher_unlock")
    program_order = (s_lock < s_check, s_check < s_press, s_press < s_unlock,
                     w_poll < w_lock, w_lock < w_release, w_release < w_unlock)
    mutual_exclusion = Or(s_unlock < w_lock, w_unlock < s_lock)
    latch_monotone = (s_check < t_trip, t_trip < w_poll)  # the check read false; the watcher read true
    checks.prove("a hold pressed after a clear stop check is released by the stop watcher",
                 (*program_order, mutual_exclusion, *latch_monotone), s_press < w_release)
    checks.counterexample("without the ledger lock a press can slip in after the watcher's release",
                          (*program_order, *latch_monotone, s_press > w_release),
                          {"press": s_press, "watcher_release": w_release})

    # Lock order. An edge A -> B means "B is acquired while A is held".
    #   ledger -> backend_input: cua_input.cpp press_key/release_all run under the ledger mutex and call
    #       gui.key_down / backend.key, which lock CaptureBackend::input_mutex_ (visual_session.cpp:64).
    #   uia_channel -> uia_reply: Worker::run enqueues a job holding its DropGuard (uia_client.hpp:238).
    #   locate_found, pause_shared, watcher_wait are leaves (locate_tools.cpp:363,370;
    #       screensaver_tools.cpp:1231-1300; stop_release_watcher.hpp:40, unlocked before release_()).
    nodes = ["ledger", "backend_input", "uia_channel", "uia_reply", "locate_found", "pause_shared",
             "watcher_wait"]
    edges = [("ledger", "backend_input"), ("uia_channel", "uia_reply")]
    rank = {name: Int(f"rank_{name}") for name in nodes}
    checks.exists("the observed lock-order edges admit a strict ranking, so the lock graph is acyclic",
                  (Distinct(*rank.values()), *[And(rank[a] >= 0, rank[a] < len(nodes)) for a in nodes],
                   *[rank[a] < rank[b] for a, b in edges]), rank)
    backend = source_text("native/visual_session.cpp")
    backend = backend[backend.index("class CaptureBackend"):backend.index("using parity::ToolResult;")]
    checks.fact("the backend input lock is never held while touching the held-input ledger",
                not re.search(r"held_inputs|HeldInputLedger|cua_input|cua_release|cua_held", backend),
                {"scope": "native/visual_session.cpp class CaptureBackend"})

    # Proof lifetimes across routes (visual_session.cpp pointer() lines 504-537).
    live_before = Bool("legacy_proof_live")
    id_matches = Bool("capture_id_matches")
    # A wrong id throws at lines 505-508 without invalidating anything; a matching id proceeds (the
    # SDK's call_tool consumes the proof; assumed, libautogui.a is precompiled) or invalidates on
    # a coordinate or monitor error (lines 511-534).
    live_after = And(live_before, Not(id_matches))
    checks.counterexample("a legacy pointer attempt with a wrong capture_id leaves the single-use proof live",
                          (live_before, Not(id_matches), live_after),
                          {"proof_live_before": live_before, "id_matches": id_matches,
                           "proof_live_after": live_after})
    # parity call_pointer() lines 532-533 moves the proof out and resets session.capture before
    # comparing ids, so a parity attempt never leaves it live
    # (confirmed black-box by verification/repro/proof_wrong_id.py, not modelled).

    # Nested legacy `run` (visual_session.cpp run() 539-567; tools.json steps maxItems 8 and the
    # step enum contains "run"). Parity batch_tools.cpp:20,97 forbids run/app_launch/screensaver.
    fan = const("include/autogui/mcp_session.hpp", "kMaxRunSteps")
    depth_cap = const("include/autogui/mcp_session.hpp", "kMaxRunNestingDepth")
    work = [Int(f"dispatches_at_depth_{d}") for d in range(depth_cap + 1)]
    recurrence = [work[depth_cap] == 1] + [work[d] == 1 + fan * work[d + 1] for d in range(depth_cap)]
    checks.counterexample("one legacy run request can execute far more than kMaxRunSteps tool calls",
                          (*recurrence, work[0] > fan),
                          {"dispatches_in_one_request": work[0]})
    parity_calls, parity_steps = Ints("parity_batch_dispatches parity_steps")
    checks.prove("a parity batch cannot nest (batch_tools.cpp forbids run): at most kMaxRunSteps + 1 dispatches",
                 (fan == const("native/parity/batch_tools.cpp", "max_steps"), parity_steps >= 1,
                  parity_steps <= fan, parity_calls == 1 + parity_steps),
                 parity_calls <= fan + 1)


def decode_and_allocation(checks):
    """native/parity/image_file.cpp decode_image_bytes + call_locate ordering."""
    cap = const("native/parity/locate_tools.hpp", "kMaxTemplatePixels")
    width, height, file_bytes = Ints("ihdr_width ihdr_height file_bytes")
    allocated = width * height * (4 + 3)  # raw BGRA8 (image_file.cpp:312) + rgb (:316), before the cap
    deflate_ratio = 1032                  # zlib's maximum compression ratio for runs of equal bytes
    checks.counterexample("a small PNG forces allocations proportional to its declared pixels before the cap runs",
                          (file_bytes >= 1, file_bytes <= 40_000, width >= 1, height >= 1,
                           width * height > cap, height * (width + 1) <= deflate_ratio * file_bytes,
                           allocated >= 200_000_000),
                          {"ihdr_width": width, "ihdr_height": height, "file_bytes": file_bytes,
                           "bytes_allocated_before_cap_check": allocated})
    # kMaxTemplatePixels would bound the allocation if it ran first.
    checks.prove("with the 4 MP cap applied first the decode allocation would be bounded",
                 (width >= 1, height >= 1, width * height <= cap), allocated <= 7 * cap)


def catalog_lint(checks):
    """Static facts about the checked-in catalogs that the redaction policy relies on."""
    catalogs = [ROOT / "native/parity/rsautogui_tools.json", ROOT / "native/tools.json",
                *sorted((ROOT / "native/parity/cua").glob("*.json"))]
    string_fields = {}
    for path in catalogs:
        data = json.loads(path.read_text(encoding="utf-8"))
        tools = data["tools"] if isinstance(data, dict) else data
        for tool in tools:
            for key, schema in tool["inputSchema"].get("properties", {}).items():
                if schema.get("type") == "string" and "enum" not in schema:
                    string_fields.setdefault(tool["name"], set()).add(key)
    redaction = source_text("native/parity/argument_redaction.cpp")
    literal_keys = set(re.findall(r'key == "(\w+)"', redaction))
    checks.fact("`text` is the key the redaction special case protects, and tools declare it",
                "text" in literal_keys and any("text" in fields for fields in string_fields.values()),
                {"special_cased_keys": sorted(literal_keys)})
    checks.fact("redaction's clipboard_write `value` branch is dead: the schema only declares `text`",
                "value" not in string_fields["clipboard_write"],
                {"clipboard_write_string_fields": sorted(string_fields["clipboard_write"])},
                finding=True)
    others = sorted(f"{tool}.{key}" for tool, keys in string_fields.items() for key in keys
                    if key != "text" and not (tool == "app_launch" and key == "args"))
    checks.fact("every other free-form string argument is logged verbatim, clipped to 300 characters",
                True, {"count": len(others), "fields": others}, finding=True)


def main():
    checks = Checks()
    for group in (capture_geometry, exact_locator, protocol_and_proofs, native_state,
                  pipeline_arithmetic, template_statistics, fft_tiling, png_and_base64,
                  redaction_and_protocol, state_machines, decode_and_allocation, catalog_lint):
        group(checks)
    print(json.dumps({"solver": get_version_string(), "checks": checks.results}, indent=2))
    return int(any(result["status"] == "FAIL" for result in checks.results))


if __name__ == "__main__":
    raise SystemExit(main())
