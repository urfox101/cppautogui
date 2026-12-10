"""Deterministic regressions for native MCP framing and Windows release fixes.

Only protocol requests, screen-size queries, and already-closed screensaver
helper leases are used. Logs and any recovery journal are confined to a test
directory. No desktop input, clipboard access, or saver change is needed.
"""

from itertools import product
import hashlib
import json
import os
from pathlib import Path
import re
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


ROOT = Path(__file__).resolve().parents[1]


def raw_literals(text):
    return re.findall(r'R"(\w+)\((.*?)\)\1"', text, re.S)


def generated_catalog_properties(executable, root, build_dir):
    """PR #10 generates tool catalogs at configure time; the text must be
    the JSON source unchanged, and the server must serve it."""
    sources = {
        "tools_data.hpp": [ROOT / "native/parity/rsautogui_tools.json"],
        "catalog_data.hpp": [ROOT / "native/tools.json"],
        "cua_tools_data.hpp": [ROOT / f"native/parity/cua/{m}.json"
                               for m in ("input", "clipboard", "observe", "recording")],
    }
    checked = 0
    for name, files in sources.items():
        literals = raw_literals((build_dir / name).read_text(encoding="utf-8"))
        check(len(literals) == len(files), f"{name}: unexpected number of literals")
        for (delimiter, body), source in zip(literals, files, strict=True):
            text = source.read_text(encoding="utf-8")
            check(f"){delimiter}\"" not in text, f"{source.name} contains its raw-string terminator")
            check(json.loads(body) == json.loads(text), f"{name} differs from {source.name}")
            checked += 1
    status, replies = exchange(executable, root, [
        request("initialize", 1), request("notifications/initialized"), request("tools/list", 2)])
    tools = replies[1]["result"]["tools"]
    names = [tool["name"] for tool in tools]
    check(len(tools) == 42 and len(set(names)) == 42, f"tool count/uniqueness changed: {len(tools)}")
    parity = json.loads(sources["tools_data.hpp"][0].read_text(encoding="utf-8"))
    check(tools[:len(parity)] == parity, "served parity prefix differs from its JSON source")
    print(f"PASS generated catalogs: {checked} literals equal their JSON and 42 unique tools served")


def packaging_properties():
    """Static checks of the installer inputs, checksums and workflows (d090d6b,
    b633eb2, 53103c0, 4560f24). Nothing is installed or executed."""
    sums = [line.split(None, 1) for line in (ROOT / "SHA256SUMS.txt").read_text().splitlines() if line.strip()]
    check(len(sums) == 6, "SHA256SUMS.txt entry count changed")
    for digest, name in sums:
        name = name.strip().lstrip("*")
        actual = hashlib.sha256((ROOT / name).read_bytes()).hexdigest()
        check(actual == digest, f"checksum mismatch for {name}")

    iss = (ROOT / "packaging/cppautogui.iss").read_text(encoding="utf-8")
    sources = re.findall(r'^Source: "([^"]+)"', iss, re.M)
    for source in sources:
        matches = list(ROOT.glob(source.replace("\\", "/")))
        check(matches, f"installer source does not exist: {source}")
    script = (ROOT / "packaging/build-windows-installer.ps1").read_text(encoding="utf-8")
    required = re.findall(r"^\s*'([^']+)',?$", script.split("$requiredFiles", 1)[1].split(")", 1)[0], re.M)
    check(required, "installer builder lists no required files")
    for relative in required:
        check(relative in sources or any(relative.startswith(s.split("*")[0]) for s in sources if "*" in s),
              f"builder requires a file the installer does not package: {relative}")
        check((ROOT / relative.replace("\\", "/")).exists() or relative.startswith("windows-x86_64"),
              f"required installer input missing: {relative}")
    check(len(list((ROOT / "include/autogui").glob("*.hpp"))) == 20, "public header count changed")

    sdk = (ROOT / ".github/workflows/sdk.yml").read_text(encoding="utf-8")
    compilers = re.findall(r"\bg\+\+(?:-\d+)?\b(?!\s*\))", sdk)
    check(compilers and all(c == "g++-12" for c in compilers), f"Linux job does not consistently use g++-12: {compilers}")
    visual = (ROOT / ".github/workflows/native-visual.yml").read_text(encoding="utf-8")
    paths = re.findall(r"^\s+- '([^']+)'$", visual.split("paths:", 1)[1].split("pull_request:", 1)[0], re.M)
    check({"native/**", "tests/**", "packaging/**"} <= set(paths), "scoped CI trigger paths changed")
    for path in paths:
        check(list(ROOT.glob(path)), f"CI trigger path matches nothing: {path}")
    for workflow in (sdk, visual):
        for script_path in set(re.findall(r"(?:tests|packaging)/[\w.-]+\.(?:py|ps1|cpp|iss)", workflow)):
            check((ROOT / script_path).exists(), f"workflow references a missing file: {script_path}")
    live = visual.index("screensaver_watchdog_smoke.py")
    check(visual.index("Build, test and stage") < live and "--live" in visual[live:live + 200],
          "live screensaver recovery step must follow the build")
    version = re.search(r"project\(cppautogui_visual VERSION (\S+)", (ROOT / "native/CMakeLists.txt").read_text()).group(1)
    check(f"-Version {version}" in visual and (ROOT / f"docs/releases/v{version}.md").exists(),
          "workflow installer version or release notes disagree with the CMake version")
    print(f"PASS packaging: {len(sums)} checksums, {len(sources)} installer sources, "
          f"{len(compilers)} g++ uses, {len(paths)} CI path filters")


def main():
    executable = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="cppautogui-history-mcp-") as sandbox:
        root = Path(sandbox)
        framing_properties(executable, root)
        initialization_properties(executable, root)
        action_log_settings(executable, root)
        closed_lease_properties(executable, root)
        packaging_properties()
        if len(sys.argv) > 2:
            generated_catalog_properties(executable, root, Path(sys.argv[2]).resolve(strict=True))


if __name__ == "__main__":
    main()
