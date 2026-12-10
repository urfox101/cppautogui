"""Check arithmetic and transition models for the native Windows MCP server."""

import json

from z3 import (
    And, BitVec, Bool, Concat, If, Implies, Int, Ints, IntToStr, Length, Not, Or,
    Solver, Strings, UGT, get_version_string, sat, unsat,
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


def main():
    checks = Checks()
    for group in (capture_geometry, exact_locator, protocol_and_proofs, native_state):
        group(checks)
    print(json.dumps({"solver": get_version_string(), "checks": checks.results}, indent=2))
    return int(any(result["status"] == "FAIL" for result in checks.results))


if __name__ == "__main__":
    raise SystemExit(main())
