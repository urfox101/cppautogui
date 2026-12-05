"""Smoke test for the cua extension tools of the native Windows MCP server.

Each section is a function that opens its own MCP connection, so a failure
names the section that broke. Without --pointer only read-only tools,
argument validation and clipboard text are used. With --pointer the test also
moves the real pointer, holds and releases shift, and makes one middle-button
click at the current pointer position. Run --pointer only on an interactive
desktop with the mouse idle.
"""

import argparse
from contextlib import contextmanager
import base64
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

CUA_DIR = Path(__file__).resolve().parents[1] / "native" / "parity" / "cua"
CUA_DEFINITIONS = [tool for module in ("input", "clipboard", "observe", "recording")
                   for tool in json.loads((CUA_DIR / f"{module}.json").read_text(encoding="utf-8"))]
CUA_NAMES = [tool["name"] for tool in CUA_DEFINITIONS]
# Tools that move the pointer or press a button when their arguments are accepted.
POINTER_TOOLS = {"mouse_down", "mouse_up"}
SAMPLE_CLIPBOARD = "cua smoke 漢字 é ☃ \U0001F600"


def require(condition, message):
    if not condition:
        raise AssertionError(message)


class Client:
    def __init__(self, executable):
        self.process = subprocess.Popen(
            [str(executable), "mcp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            text=True, encoding="utf-8")
        self.next_id = 0
        self.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                    "clientInfo": {"name": "cua-smoke", "version": "1"}})
        self.send({"jsonrpc": "2.0", "method": "notifications/initialized"})

    def send(self, message):
        self.process.stdin.write(json.dumps(message) + "\n")
        self.process.stdin.flush()

    def request(self, method, params=None):
        self.next_id += 1
        message = {"jsonrpc": "2.0", "id": self.next_id, "method": method}
        if params is not None:
            message["params"] = params
        self.send(message)
        line = self.process.stdout.readline()
        require(line, f"server closed the stream during {method}")
        response = json.loads(line)
        require(response.get("id") == self.next_id, f"unexpected response id for {method}")
        require("error" not in response, f"{method} failed: {response.get('error')}")
        return response["result"]

    def call(self, name, arguments=None):
        return self.request("tools/call", {"name": name, "arguments": arguments or {}})

    def ok(self, name, arguments=None):
        result = self.call(name, arguments)
        require(result["isError"] is False, f"{name} failed: {result['content'][0]['text']}")
        return result

    def close(self):
        self.process.stdin.close()
        require(self.process.wait(timeout=10) == 0, "server exited with an error")


@contextmanager
def connect(executable):
    client = Client(executable)
    try:
        yield client
    finally:
        client.close()


def png_size(result):
    images = [block for block in result["content"] if block["type"] == "image"]
    require(len(images) == 1 and images[0]["mimeType"] == "image/png", "expected one PNG block")
    data = base64.b64decode(images[0]["data"])
    require(data[:8] == b"\x89PNG\r\n\x1a\n", "image block is not a PNG")
    return int.from_bytes(data[16:20], "big"), int.from_bytes(data[20:24], "big")


def text_of(result):
    structured = result.get("structuredContent") or {}
    if isinstance(structured, dict) and "text" in structured:
        return structured["text"]
    return "".join(block.get("text", "") for block in result["content"] if block["type"] == "text")


def primary_display(client):
    displays = client.ok("displays_list")["structuredContent"]["displays"]
    primary = next(d for d in displays if d["primary"])
    return primary["display"]


def section_tools_list(executable, pointer):
    with connect(executable) as client:
        tools = client.request("tools/list")["tools"]
        names = [tool["name"] for tool in tools]
        require(names[27:28] == ["screen_size"], "screen_size follows the 27 rsautogui tools")
        require(names[28:] == CUA_NAMES,
                f"cua tools must follow screen_size in order; got {names[28:]}")
        by_name = {tool["name"]: tool for tool in tools}
        for definition in CUA_DEFINITIONS:
            name = definition["name"]
            require(by_name[name]["inputSchema"] == definition["inputSchema"],
                    f"{name}: inputSchema differs from native/parity/cua")


def section_validation(executable, pointer):
    with connect(executable) as client:
        for definition in CUA_DEFINITIONS:
            name = definition["name"]
            probes = []
            # An unknown field is not sent to the pointer tools without --pointer,
            # because an accepted call would click.
            if pointer or name not in POINTER_TOOLS:
                probes.append({"nope": 1})
            if definition["inputSchema"].get("required"):
                probes.append({})
            for arguments in probes:
                result = client.call(name, arguments)
                require(result["isError"] is True,
                        f"{name} accepted invalid arguments {arguments}")


def section_read_only(executable, pointer):
    with connect(executable) as client:
        health = client.ok("health_report")["structuredContent"]
        require("version" in health, "health_report has version")
        require(isinstance(health["problems"], list), "health_report has a problems list")
        apps = client.ok("list_apps")["structuredContent"]
        if isinstance(apps, dict):
            apps = apps.get("apps")
        require(isinstance(apps, list), "list_apps returns a list")
        status = client.ok("recording_status")["structuredContent"]
        require(status["recording"] is False, "no recording is active at start")


def section_capture_zoom(executable, pointer):
    with connect(executable) as client:
        display = primary_display(client)
        shot = client.ok("display_capture", {"display": display, "max_width": 256})
        capture = shot["structuredContent"]
        capture_id = capture["capture_id"]
        zoom = client.ok("zoom", {"capture_id": capture_id, "display": display,
                                  "x": 0, "y": 0, "width": 16, "height": 16})
        # zoom reads the full-resolution frame, so a 16x16 rectangle of the
        # downscaled capture comes back at physical-pixel size.
        info = zoom["structuredContent"]
        require(png_size(zoom) == (info["image"]["width"], info["image"]["height"]),
                "zoom PNG matches its reported image size")
        require(info["image"]["width"] >= 16 and info["region"]["width"] == info["image"]["width"],
                "zoom returns the rectangle at full resolution")
        if pointer:
            # zoom leaves the proof usable, so the same capture_id moves the pointer.
            image = capture["image"]
            client.ok("pointer_move", {"capture_id": capture_id, "display": display,
                                       "x": image["width"] // 2, "y": image["height"] // 2})


def section_clipboard(executable, pointer):
    with connect(executable) as client:
        previous = text_of(client.ok("clipboard_read"))
        try:
            client.ok("clipboard_write", {"text": SAMPLE_CLIPBOARD})
            require(text_of(client.ok("clipboard_read")) == SAMPLE_CLIPBOARD,
                    "clipboard text did not round-trip")
        finally:
            if isinstance(previous, str):  # an empty or non-text clipboard has nothing to restore
                client.ok("clipboard_write", {"text": previous})


def section_recording(executable, pointer):
    with tempfile.TemporaryDirectory() as root:
        folder = os.path.join(root, "trajectory")
        with connect(executable) as client:
            client.ok("start_recording", {"directory": folder})
            client.ok("session_status")
            client.ok("health_report")
            client.ok("stop_recording")
        trajectory = Path(folder, "trajectory.jsonl")
        lines = trajectory.read_text(encoding="utf-8").splitlines()
        require(len(lines) == 2, f"expected 2 trajectory lines, got {len(lines)}")
        require("session_status" in lines[0] and "health_report" in lines[1],
                "trajectory lines name the recorded tools in call order")

        # A flattened 0.3.2 run records its steps at depth 1, whichever route
        # each step takes (screen_size: legacy, cursor_position: parity).
        legacy_folder = os.path.join(root, "legacy_run")
        with connect(executable) as client:
            client.ok("start_recording", {"directory": legacy_folder})
            client.ok("run", {"steps": [{"tool": "screen_size"}, {"tool": "cursor_position"}]})
            client.ok("stop_recording")
        entries = [json.loads(line) for line in
                   Path(legacy_folder, "trajectory.jsonl").read_text(encoding="utf-8").splitlines()]
        require([(e["tool"], e["depth"]) for e in entries]
                == [("screen_size", 1), ("cursor_position", 1), ("run", 0)],
                f"legacy run depths: {[(e['tool'], e['depth']) for e in entries]}")

        # Clipboard text must not reach the recording, in raw or JSON-escaped form.
        secret = "cua redaction probe 7f3a"
        redacted_folder = os.path.join(root, "redacted")
        with connect(executable) as client:
            previous = text_of(client.ok("clipboard_read"))
            client.ok("start_recording", {"directory": redacted_folder})
            try:
                client.ok("clipboard_write", {"text": secret})
            finally:
                if isinstance(previous, str):  # an empty or non-text clipboard has nothing to restore
                    client.ok("clipboard_write", {"text": previous})
            client.ok("stop_recording")
        content = Path(redacted_folder, "trajectory.jsonl").read_text(encoding="utf-8")
        require(len(content.splitlines()) == 2, "clipboard writes are recorded as two lines")
        require("clipboard_write" in content, "clipboard_write appears in the trajectory")
        require(secret not in content and json.dumps(secret)[1:-1] not in content,
                "clipboard text leaked into the recording")


def section_held_inputs(executable, pointer):
    if not pointer:
        return
    # Target a window this test owns: the first listed window may belong to
    # another app that refuses focus. The fixture is desktop_safety_smoke's.
    import uuid
    from visual_mcp_smoke import launch, native_api, read_line, stop
    fixture_script = Path(__file__).resolve().parent / "desktop_safety_smoke.py"
    label = "cppautogui-cua-fixture-" + uuid.uuid4().hex
    app, output = launch([sys.executable, str(fixture_script), "--fixture", label, "0"],
                         stdin=subprocess.DEVNULL)
    try:
        hwnd = read_line(output, "cua test window")["hwnd"]
        user = native_api()
        from ctypes import wintypes
        user.GetForegroundWindow.restype = wintypes.HWND
        with connect(executable) as client:
            windows = client.ok("windows_list", {"title": label})["structuredContent"]["windows"]
            require(len(windows) == 1, "--pointer needs the cua test window to be listed")
            target = windows[0]["target"]
            try:
                client.ok("key_down", {"target": target, "key": "shift"})
                require(user.GetForegroundWindow() == hwnd,
                        "key_down must bring its target to the foreground")
                client.ok("key_up", {"key": "shift"})
                client.ok("key_down", {"target": target, "key": "shift"})
                client.ok("release_inputs")
                # Without coordinates this presses at the current pointer position.
                client.ok("mouse_down", {"button": "middle"})
                client.ok("mouse_up", {"button": "middle"})
            finally:
                client.ok("release_inputs")
    finally:
        stop(app)


SECTIONS = [
    ("tools_list", section_tools_list),
    ("validation", section_validation),
    ("read_only", section_read_only),
    ("capture_zoom", section_capture_zoom),
    ("clipboard", section_clipboard),
    ("recording", section_recording),
    ("held_inputs", section_held_inputs),
]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    parser.add_argument("--pointer", action="store_true",
                        help="also move the pointer, hold and release shift, and click")
    options = parser.parse_args()
    require(sys.platform == "win32", "A usable Windows desktop session is required")
    executable = options.executable.resolve(strict=True)
    for name, section in SECTIONS:
        try:
            section(executable, options.pointer)
        except Exception as error:  # Report which section failed, then stop.
            print(f"cua MCP smoke: FAILED in section '{name}': {type(error).__name__}: {error}")
            return 1
    print(f"cua MCP smoke: ok ({len(SECTIONS)} sections, pointer={'yes' if options.pointer else 'no'})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
