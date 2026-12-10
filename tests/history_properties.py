"""Deterministic regressions for native MCP framing and Windows release fixes.

Only protocol requests, screen-size queries, and already-closed screensaver
helper leases are used. Logs and any recovery journal are confined to a test
directory. No desktop input, clipboard access, or saver change is needed.
"""

from itertools import product
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

from screensaver_watchdog_smoke import run_closed_lease


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def request(method, message_id=None, **fields):
    body = {"jsonrpc": "2.0", "method": method, **fields}
    if message_id is not None:
        body["id"] = message_id
    return json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def exchange(executable, root, frames, final_newline=True, **options):
    environment = {
        **os.environ,
        "LOCALAPPDATA": str(root),
        "AUTOGUI_OVERLAY": "0",
        "AUTOGUI_ACTION_LOG": "0",
        "AUTOGUI_ALLOW_LAUNCH": "0",
        **options,
    }
    stream = b"\n".join(frames) + (b"\n" if final_newline else b"")
    process = subprocess.run(
        [str(executable), "mcp"], input=stream, capture_output=True, env=environment,
        timeout=10, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    return process.returncode, [json.loads(line) for line in process.stdout.splitlines()]


def framing_properties(executable, root):
    limit = 1 << 20
    for offset, terminated in product(range(-4, 5), (False, True)):
        # Whitespace is inert JSON, so only the byte count changes.
        wire = request("ping", "test-\u6e2c\U0001f642").ljust(limit + offset)
        status, replies = exchange(executable, root, [wire], terminated)
        ok = offset <= 0
        check(len(replies) == 1 and (status == 0) == ok,
              f"wire length {limit + offset}, newline={terminated}: {status}, {replies}")
        if ok:
            check(replies[0]["id"] == "test-\u6e2c\U0001f642" and replies[0]["result"] == {},
                  "accepted framing changed the ping reply")
        else:
            check(replies[0]["error"]["code"] == -32600, "oversize reply was not invalid request")

    frames = []
    for depth in range(59, 71):
        frames.append(request("ping", depth, unused=None).replace(
            b'"unused":null', b'"unused":' + b"[" * depth + b"0" + b"]" * depth))
        frames += [b"{", b" \t", request("ping", f"recovery-{depth}")]
    status, replies = exchange(executable, root, frames)
    check(status == 0 and len(replies) == 36, "a syntax failure consumed another request")
    for depth, index in enumerate(range(0, 36, 3), 59):
        deep, malformed, recovery = replies[index:index + 3]
        if depth <= 63:
            check(deep["id"] == depth and deep["result"] == {}, f"valid depth rejected: {depth}")
        else:
            check(deep["error"]["code"] == -32700, f"over-depth response accepted: {depth}")
        check(malformed["error"]["code"] == -32700 and recovery["id"] == f"recovery-{depth}"
              and recovery["result"] == {}, f"malformed/deep frame poisoned recovery: {depth}")
    print("PASS framing: 18 size boundaries and 12 deep/malformed/recovery sequences")


def initialization_properties(executable, root):
    expected_prefix = json.loads((Path(__file__).resolve().parents[1] / "native" / "parity" /
                                  "rsautogui_tools.json").read_text(encoding="utf-8"))
    for trace in product(("init", "notify", "list"), repeat=3):
        frames, expected = [], []
        initialized = ready = False
        for index, action in enumerate(trace, 1):
            if action == "notify":
                frames.append(request("notifications/initialized"))
                ready |= initialized
            elif action == "init":
                frames.append(request("initialize", index))
                expected.append((index, -32600 if initialized else "initialize"))
                initialized = True
            else:
                frames.append(request("tools/list", index))
                expected.append((index, "tools" if ready else -32002))
        # Show that every stream can reach a valid list after the handshake.
        if not initialized:
            frames.append(request("initialize", 4))
            expected.append((4, "initialize"))
        frames += [request("notifications/initialized"), request("tools/list", 5)]
        expected.append((5, "tools"))
        status, replies = exchange(executable, root, frames)
        check(status == 0 and len(replies) == len(expected), f"initialization trace failed: {trace}")
        for response, (message_id, outcome) in zip(replies, expected, strict=True):
            check(response["id"] == message_id, f"id mismatch for trace {trace}")
            if outcome == "initialize":
                check(response["result"]["protocolVersion"] == "2025-11-25", "unexpected protocol version")
            elif outcome == "tools":
                tools = response["result"]["tools"]
                check(tools[:len(expected_prefix)] == expected_prefix, "public parity definitions changed")
            else:
                check(response["error"]["code"] == outcome, f"incorrect gate for trace {trace}")
    print("PASS initialization and stable catalog: all 27 length-three command traces")


def action_log_settings(executable, root):
    for bom, enabled, override in product((False, True), (False, True), ("", " OFF ", " 1 ")):
        profile = root / f"profile-{bom}-{enabled}-{override.strip()}"
        data = profile / "AutoGui"
        data.mkdir(parents=True)
        (data / "settings.json").write_text(json.dumps({"action_log": enabled}),
                                           encoding="utf-8-sig" if bom else "utf-8")
        status, replies = exchange(executable, profile, [
            request("initialize", 1), request("notifications/initialized"),
            request("tools/call", 2, params={"name": "screen_size", "arguments": {}}),
            request("tools/call", 3, params={"name": "cursor_position", "arguments": {}}),
        ], AUTOGUI_ACTION_LOG=override)
        check(status == 0 and len(replies) == 3 and all(not reply["result"]["isError"]
              for reply in replies[1:]), "read-only action-log stimulus failed")
        should_log = enabled if not override else override.strip() == "1"
        rows = [json.loads(line) for file in (data / "logs").glob("actions-*.jsonl")
                for line in file.read_text(encoding="utf-8").splitlines()]
        expected = ["screen_size", "cursor_position"] if should_log else []
        check([row["tool"] for row in rows] == expected,
              f"missing, duplicate or disabled logs for BOM={bom}, settings={enabled}, env={override!r}")
    print("PASS action-log routing and settings: all 12 BOM/config/override combinations")


def closed_lease_properties(executable, root):
    durations = (("1", "2", "59", "900", "86399", "86400"),
                 ("0", "-1", "86401", "18446744073709551616", "1.5", "error"))
    with patch.dict(os.environ, {"LOCALAPPDATA": str(root)}):
        for allowed, values in enumerate(durations):
            for seconds in values:
                status, report = run_closed_lease(executable, seconds)
                if allowed == 0:
                    check(status == 0 and not report, f"already-closed lease published readiness: {seconds}")
                else:
                    check(status == 1 and b"use screensaver status" in report,
                          f"invalid duration did not report on the private pipe: {seconds}")
                check(not list(root.rglob("screensaver-pause-*.state")),
                      f"closed lease created a recovery journal: {seconds}")
    print("PASS closed lease: 6 valid and 6 invalid durations, no readiness or journal")


def main():
    executable = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="cppautogui-history-mcp-") as sandbox:
        root = Path(sandbox)
        framing_properties(executable, root)
        initialization_properties(executable, root)
        action_log_settings(executable, root)
        closed_lease_properties(executable, root)


if __name__ == "__main__":
    main()
