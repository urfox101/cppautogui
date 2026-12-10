"""Call every tool that tools/list serves, once each, against a private fixture window.

Usage: python tests/all_tools_once.py <cppautogui-control.exe> [--pointer]

The script starts `<exe> mcp`, performs the initialize handshake, checks that
tools/list matches the 42 served tools this plan covers, and then calls each of
them once with valid arguments. Every tool's designated call is timed and
recorded; helper calls (a fresh capture before a pointer tool, the clipboard
save and restore) are not recorded as rows of their own.

Without --pointer only tools that send no keyboard, mouse or pointer input run.
The 13 input tools are reported as SKIPPED and the run can still pass. With
--pointer all 42 run, and a skipped input tool makes the run fail.

All input is sent only to a fixture window this script creates with a random
title. The script never acts on another window. The clipboard text is saved
before and restored after, the cursor position is restored, release_inputs
runs at the end of the input section, and the server is terminated in a
finally block with a timeout on every read.
"""

import argparse
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import queue
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid
import zlib

REPO = Path(__file__).resolve().parents[1]
PARITY = REPO / "native" / "parity"
REFERENCE = PARITY / "rsautogui_tools.json"
CUA_MODULES = ("input", "clipboard", "observe", "recording")
PROTOCOL_VERSION = "2025-06-18"
CALL_TIMEOUT = 60.0
GA_ROOT = 2
CREATE_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)

# Expected refusals: the call must fail with exactly this code and count as passed.
EXPECTED_ERRORS = {"app_launch": ("permission_denied",)}

# Fixture geometry (client pixels of the fixture window).
WIN_W, WIN_H = 320, 240
CANVAS_H = 150
RED = (221, 46, 68)
BLUE = (33, 131, 222)
WHITE = (255, 255, 255)
BLACK = (0, 0, 0)
MARKER_COLORS = ((RED, BLUE), (WHITE, BLACK))  # 2x2 quadrants, 24 px each
QUAD = 24
MARKER_X, MARKER_Y = 24, 24
EDIT_X, EDIT_Y, EDIT_W, EDIT_H = 10, 165, 300, 24
BUTTON_X, BUTTON_Y, BUTTON_W, BUTTON_H = 10, 200, 120, 26

TYPED_TEXT = "cppautogui-marker"
PASTED_TEXT = "cppautogui-paste"
CLIPBOARD_TEXT = "cppautogui all-tools clipboard marker"
HARMLESS_KEY = "shift"  # a lone modifier: no effect in the fixture and no reserved chord

SCOPE_ANY = "any"
SCOPE_POINTER = "pointer"  # sends keyboard, mouse or pointer input


class StepFailed(Exception):
    pass


class ServerLost(Exception):
    pass


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def native_api():
    user = ctypes.WinDLL("user32", use_last_error=True)
    user.SetProcessDpiAwarenessContext.argtypes = (wintypes.HANDLE,)
    if not user.SetProcessDpiAwarenessContext(-4):
        raise ctypes.WinError(ctypes.get_last_error())
    user.GetCursorPos.argtypes = (ctypes.POINTER(wintypes.POINT),)
    user.SetCursorPos.argtypes = (ctypes.c_int, ctypes.c_int)
    user.GetForegroundWindow.restype = wintypes.HWND
    user.GetAncestor.argtypes = (wintypes.HWND, wintypes.UINT)
    user.GetAncestor.restype = wintypes.HWND
    user.SetFocus.argtypes = (wintypes.HWND,)
    user.SetFocus.restype = wintypes.HWND
    user.CreateWindowExW.argtypes = (
        wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
        ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
        wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID)
    user.CreateWindowExW.restype = wintypes.HWND
    return user


def cursor(user):
    point = wintypes.POINT()
    if not user.GetCursorPos(ctypes.byref(point)):
        raise ctypes.WinError(ctypes.get_last_error())
    return point.x, point.y


def foreground(user):
    return user.GetForegroundWindow()


def hex_color(rgb):
    return "#{:02x}{:02x}{:02x}".format(*rgb)


def write_template(path):
    """Writes the 2x2 quadrant marker that the fixture draws, as a 48x48 PNG."""
    size = QUAD * 2
    raw = bytearray()
    for y in range(size):
        raw.append(0)  # filter type None
        for x in range(size):
            raw += bytes(MARKER_COLORS[y // QUAD][x // QUAD])

    def chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data
                + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF))

    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(bytes(raw)))
           + chunk(b"IEND", b""))
    with open(path, "wb") as handle:
        handle.write(png)


def fixture_main(title, left, top):
    """Child process: a titled window with a painted canvas, a native Edit and a Button."""
    import tkinter as tk

    user = native_api()
    kernel32 = ctypes.WinDLL("kernel32")
    kernel32.GetModuleHandleW.argtypes = (wintypes.LPCWSTR,)
    kernel32.GetModuleHandleW.restype = wintypes.HINSTANCE

    root = tk.Tk()
    root.title(title)
    root.geometry(f"{WIN_W}x{WIN_H}+{left}+{top}")
    root.resizable(False, False)
    # Topmost so that a capture of the fixture never reads another app's pixels.
    root.attributes("-topmost", True)
    canvas = tk.Canvas(root, width=WIN_W, height=CANVAS_H, highlightthickness=0, borderwidth=0)
    canvas.place(x=0, y=0)
    half = WIN_W // 2
    canvas.create_rectangle(0, 0, half, CANVAS_H, fill=hex_color(RED), outline="")
    canvas.create_rectangle(half, 0, WIN_W, CANVAS_H, fill=hex_color(BLUE), outline="")
    for row in range(2):
        for col in range(2):
            x0 = MARKER_X + col * QUAD
            y0 = MARKER_Y + row * QUAD
            canvas.create_rectangle(x0, y0, x0 + QUAD, y0 + QUAD,
                                    fill=hex_color(MARKER_COLORS[row][col]), outline="")
    root.update()
    top_hwnd = user.GetAncestor(root.winfo_id(), GA_ROOT)
    instance = kernel32.GetModuleHandleW(None)
    child_style = 0x40000000 | 0x10000000 | 0x00010000  # WS_CHILD | WS_VISIBLE | WS_TABSTOP
    edit = user.CreateWindowExW(0, "Edit", "", child_style | 0x00800000 | 0x0080,  # WS_BORDER | ES_AUTOHSCROLL
                                EDIT_X, EDIT_Y, EDIT_W, EDIT_H, top_hwnd, None, instance, None)
    button = user.CreateWindowExW(0, "Button", "Mark", child_style,  # BS_PUSHBUTTON is 0
                                  BUTTON_X, BUTTON_Y, BUTTON_W, BUTTON_H, top_hwnd, None, instance, None)
    if not edit or not button:
        print(json.dumps({"error": "could not create native controls"}), flush=True)
        return 2
    user.SetFocus(edit)
    root.update()
    print(json.dumps({"title": title, "hwnd": int(top_hwnd)}), flush=True)
    root.mainloop()
    return 0


def pump(pipe, lines):
    try:
        for line in pipe:
            lines.put(line)
    finally:
        lines.put(None)


def start_fixture(label, left, top):
    process = subprocess.Popen(
        [sys.executable, str(Path(__file__).resolve()), "--fixture", label, str(left), str(top)],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
        text=True, encoding="utf-8", creationflags=CREATE_NO_WINDOW)
    lines = queue.Queue()
    threading.Thread(target=pump, args=(process.stdout, lines), daemon=True).start()
    try:
        line = lines.get(timeout=15)
    except queue.Empty:
        stop_process(process)
        raise RuntimeError("fixture window did not report ready within 15 s")
    if line is None:
        stop_process(process)
        raise RuntimeError("fixture window exited before it was ready")
    return process, json.loads(line)


def stop_process(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)
    for pipe in (process.stdin, process.stdout):
        if pipe is not None:
            pipe.close()


class Server:
    """Newline-delimited JSON-RPC over stdio with a timeout on every read."""

    def __init__(self, executable, stderr_path):
        env = dict(os.environ)
        env.pop("AUTOGUI_ALLOW_LAUNCH", None)  # app_launch must stay refused
        self._stderr = open(stderr_path, "w", encoding="utf-8")
        self.process = subprocess.Popen(
            [str(executable), "mcp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=self._stderr, text=True, encoding="utf-8", env=env)
        self._lines = queue.Queue()
        threading.Thread(target=pump, args=(self.process.stdout, self._lines), daemon=True).start()
        self._next_id = 0

    def _send(self, message):
        try:
            self.process.stdin.write(json.dumps(message) + "\n")
            self.process.stdin.flush()
        except (OSError, ValueError) as error:
            raise ServerLost(f"could not write to the server: {error}") from error

    def notify(self, method):
        self._send({"jsonrpc": "2.0", "method": method})

    def request(self, method, params=None, timeout=CALL_TIMEOUT):
        self._next_id += 1
        message = {"jsonrpc": "2.0", "id": self._next_id, "method": method}
        if params is not None:
            message["params"] = params
        self._send(message)
        try:
            line = self._lines.get(timeout=timeout)
        except queue.Empty as error:
            raise ServerLost(f"no response to {method} within {timeout} s") from error
        if line is None:
            raise ServerLost(f"server closed its output during {method}")
        response = json.loads(line)
        if response.get("id") != self._next_id:
            raise ServerLost(f"response id mismatch for {method}")
        if "error" in response:
            raise ServerLost(f"JSON-RPC error for {method}: {response['error']}")
        return response["result"]

    def call(self, name, arguments, timeout=CALL_TIMEOUT):
        """Returns the tools/call result. A JSON-RPC error becomes an isError result."""
        self._next_id += 1
        message = {"jsonrpc": "2.0", "id": self._next_id, "method": "tools/call",
                   "params": {"name": name, "arguments": arguments}}
        self._send(message)
        try:
            line = self._lines.get(timeout=timeout)
        except queue.Empty as error:
            raise ServerLost(f"no response to {name} within {timeout} s") from error
        if line is None:
            raise ServerLost(f"server closed its output during {name}")
        response = json.loads(line)
        if response.get("id") != self._next_id:
            raise ServerLost(f"response id mismatch for {name}")
        if "error" in response:
            error = response["error"]
            return {"isError": True, "content": [],
                    "structuredContent": {"code": f"jsonrpc_{error.get('code')}",
                                          "message": str(error.get("message", ""))}}
        return response["result"]

    def close(self):
        try:
            self.process.stdin.close()
        except OSError:
            pass
        try:
            code = self.process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            code = self.process.wait()
        self._stderr.close()
        return code

    def alive(self):
        return self.process.poll() is None


class Record:
    def __init__(self, name, scope):
        self.name = name
        self.scope = scope
        self.status = "PENDING"
        self.code = None
        self.ms = None
        self.detail = ""

    def as_dict(self):
        return {"tool": self.name, "scope": self.scope, "status": self.status,
                "code": self.code, "ms": None if self.ms is None else round(self.ms, 1),
                "detail": self.detail}


def structured(result):
    value = result.get("structuredContent")
    return value if isinstance(value, dict) else {}


def clipboard_text(result):
    value = structured(result).get("text")
    return value if isinstance(value, str) else None


class Run:
    def __init__(self, server, pointer, label, hwnd, template, recording_dir, display_left, display_top):
        self.server = server
        self.pointer = pointer
        self.label = label
        self.hwnd = hwnd
        self.template = template
        self.recording_dir = recording_dir
        self.user = None
        self.current = None
        self.display = None
        self.target = None
        self.input_ready = False
        self.fixture_left = display_left
        self.fixture_top = display_top

    # Recorded call: the designated call of the tool in self.current.
    def tool(self, name, arguments=None):
        record = self.current
        require(record is not None and record.name == name, f"internal: {name} called outside its row")
        started = time.perf_counter()
        result = self.server.call(name, arguments or {})
        record.ms = (time.perf_counter() - started) * 1000
        if result.get("isError"):
            body = structured(result)
            code = body.get("code", "unknown")
            record.code = code
            message = str(body.get("message") or "")
            if code in EXPECTED_ERRORS.get(name, ()):
                record.status = "EXPECTED_ERROR"
                record.detail = message
                return result
            record.status = "ERROR"
            record.detail = message
            raise StepFailed(f"{name} returned {code}: {message}")
        record.status = "OK"
        return result

    # Helper call: needed to prepare arguments, not a row of its own.
    def helper(self, name, arguments=None):
        result = self.server.call(name, arguments or {})
        if result.get("isError"):
            raise StepFailed(f"helper {name} returned {structured(result).get('code')}")
        return result

    def check(self, condition, message):
        if not condition:
            if self.current is not None:
                self.current.status = "FAIL"
                self.current.detail = message
            raise StepFailed(message)

    def fresh_capture(self):
        """A single-use proof for the next pointer tool; the capture is of the fixture."""
        result = self.helper("capture", {"target": self.target, "max_width": 256})
        body = structured(result)
        image = body["image"]
        return body["capture_id"], image["width"], image["height"]

    def ensure_focus(self):
        if self.target is None:
            self.input_ready = False
            return
        if foreground(self.user) != self.hwnd:
            try:
                self.helper("window_control", {"target": self.target, "action": "activate"})
            except StepFailed:
                pass
        deadline = time.monotonic() + 1.0
        while foreground(self.user) != self.hwnd and time.monotonic() < deadline:
            time.sleep(0.05)
        self.input_ready = foreground(self.user) == self.hwnd


# ---- Steps: one per served tool, in call order. Each calls its tool exactly once. ----

def s_session_status(r):
    body = structured(r.tool("session_status"))
    r.check("ready" in body and "has_capture_proof" in body, "session_status fields missing")


def s_cursor_position(r):
    body = structured(r.tool("cursor_position"))
    r.check(isinstance(body.get("x"), int) and isinstance(body.get("y"), int), "cursor position missing")


def s_screen_size(r):
    body = structured(r.tool("screen_size"))
    r.check(body.get("width", 0) > 0 and body.get("height", 0) > 0, "screen size not positive")


def s_health_report(r):
    body = structured(r.tool("health_report"))
    r.check("version" in body, "health_report has no version")


def s_list_apps(r):
    r.tool("list_apps")


def s_recording_status(r):
    body = structured(r.tool("recording_status"))
    r.check(body.get("recording") is False, "a recording was already active")


def s_start_recording(r):
    r.tool("start_recording", {"directory": r.recording_dir})


def s_displays_list(r):
    displays = structured(r.tool("displays_list")).get("displays") or []
    primary = [d for d in displays if d.get("primary")]
    r.check(len(primary) == 1, "expected exactly one primary display")
    r.display = primary[0]["display"]


def s_display_capture(r):
    body = structured(r.tool("display_capture", {"display": r.display, "max_width": 256}))
    r.check(body.get("image", {}).get("width", 0) > 0, "display capture has no image")


def s_windows_list(r):
    windows = structured(r.tool("windows_list", {"title": r.label})).get("windows") or []
    matches = [w for w in windows if w.get("title") == r.label]
    r.check(len(matches) == 1, f"fixture window not listed exactly once ({len(matches)} matches)")
    r.target = matches[0]["target"]


def s_window_wait(r):
    windows = structured(r.tool("window_wait", {"state": "present", "title": r.label,
                                               "timeout": 5})).get("windows") or []
    matches = [w for w in windows if w.get("title") == r.label]
    r.check(len(matches) == 1, "window_wait did not return the fixture")
    r.target = matches[0]["target"]  # the listing above is retired by window_wait


def s_window_control(r):
    # Activation is only needed when input is sent; otherwise inspect, which changes nothing.
    action = "activate" if r.pointer else "inspect"
    r.tool("window_control", {"target": r.target, "action": action})


def s_window_to_display(r):
    r.tool("window_to_display", {"target": r.target, "display": r.display})


def s_capture(r):
    body = structured(r.tool("capture", {"target": r.target, "max_width": 256}))
    r.check("capture_id" in body, "capture returned no capture_id")


def s_locate(r):
    r.tool("locate", {"target": r.target, "template": r.template, "confidence": 0.9, "timeout": 2})


def s_ui_snapshot(r):
    body = structured(r.tool("ui_snapshot", {"target": r.target, "max_nodes": 50, "max_depth": 6}))
    r.check(bool(body.get("nodes")), "ui_snapshot returned no nodes")


def s_ui_wait(r):
    r.tool("ui_wait", {"target": r.target, "text": "Mark", "state": "present", "timeout": 2})


def s_ui_click(r):
    r.tool("ui_click", {"target": r.target, "role": "Button", "name": "Mark", "action": "invoke"})


def s_ui_set_value(r):
    r.tool("ui_set_value", {"target": r.target, "role": "Edit", "text": TYPED_TEXT})


def s_wait_change(r):
    body = structured(r.tool("wait_change", {"target": r.target, "timeout": 0.5, "threshold": 0.5}))
    r.check("changed" in body, "wait_change reported no result")


def s_clipboard_write(r):
    r.tool("clipboard_write", {"text": CLIPBOARD_TEXT})


def s_clipboard_read(r):
    result = r.tool("clipboard_read")
    r.check(clipboard_text(result) == CLIPBOARD_TEXT, "clipboard text did not round-trip")


def s_zoom(r):
    capture_id, _, _ = r.fresh_capture()
    body = structured(r.tool("zoom", {"capture_id": capture_id, "target": r.target,
                                     "x": 0, "y": 0, "width": 16, "height": 16}))
    r.check("image" in body, "zoom returned no image")


def s_get_window_state(r):
    body = structured(r.tool("get_window_state", {"target": r.target, "max_width": 256}))
    r.check("ui" in body, "get_window_state returned no UI tree")


def s_run(r):
    body = structured(r.tool("run", {"steps": [
        {"tool": "session_status", "arguments": {}},
        {"tool": "cursor_position", "arguments": {}},
    ], "settle_ms": 0}))
    r.check(body.get("completed") == 2 and body.get("stopped_at") is None, "run did not complete")


def s_screensaver(r):
    # Status only: the saver setting is read, never changed.
    r.tool("screensaver", {"action": "status"})


def s_app_launch(r):
    # Refused unless AUTOGUI_ALLOW_LAUNCH=1, which the script never sets.
    notepad = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32", "notepad.exe")
    r.tool("app_launch", {"path": notepad})


def s_click_image(r):
    r.tool("click_image", {"target": r.target, "template": r.template, "confidence": 0.9, "timeout": 2})


def s_click_at(r):
    capture_id, width, height = r.fresh_capture()
    r.tool("click_at", {"capture_id": capture_id, "target": r.target,
                        "x": width // 4, "y": height // 4, "button": "left", "clicks": 1})


def s_pointer_move(r):
    capture_id, width, height = r.fresh_capture()
    r.tool("pointer_move", {"capture_id": capture_id, "target": r.target,
                            "x": width // 4, "y": height // 4})


def s_drag(r):
    capture_id, width, height = r.fresh_capture()
    r.tool("drag", {"capture_id": capture_id, "target": r.target,
                    "x": width // 4, "y": height // 4, "to_x": width // 2, "to_y": height // 4,
                    "button": "left", "duration_ms": 200})


def s_scroll(r):
    capture_id, width, height = r.fresh_capture()
    r.tool("scroll", {"capture_id": capture_id, "target": r.target,
                      "x": width // 4, "y": height // 4, "clicks": 1, "horizontal": False})


def s_type_text(r):
    r.tool("type_text", {"target": r.target, "text": TYPED_TEXT})


def s_hotkey(r):
    r.tool("hotkey", {"target": r.target, "keys": [HARMLESS_KEY]})


def s_drag_path(r):
    capture_id, width, height = r.fresh_capture()
    r.tool("drag_path", {"capture_id": capture_id, "target": r.target,
                         "points": [{"x": width // 4, "y": height // 4},
                                    {"x": width // 3, "y": height // 3},
                                    {"x": width // 2, "y": height // 4}],
                         "button": "left", "duration_ms": 300})


def s_paste_text(r):
    r.tool("paste_text", {"target": r.target, "text": PASTED_TEXT, "restore_clipboard": True})


def s_key_down(r):
    r.tool("key_down", {"target": r.target, "key": "shift"})


def s_key_up(r):
    r.tool("key_up", {"key": "shift"})


def s_mouse_down(r):
    capture_id, width, height = r.fresh_capture()
    r.tool("mouse_down", {"capture_id": capture_id, "target": r.target,
                          "x": width // 4, "y": height // 4, "button": "middle"})


def s_mouse_up(r):
    r.tool("mouse_up", {"button": "middle"})  # releases at the current pointer position


def s_release_inputs(r):
    r.tool("release_inputs")


def s_stop_recording(r):
    r.tool("stop_recording")
    trajectory = os.path.join(r.recording_dir, "trajectory.jsonl")
    r.check(os.path.exists(trajectory), "stop_recording wrote no trajectory")


PLAN = [
    ("session_status", SCOPE_ANY, s_session_status),
    ("cursor_position", SCOPE_ANY, s_cursor_position),
    ("screen_size", SCOPE_ANY, s_screen_size),
    ("health_report", SCOPE_ANY, s_health_report),
    ("list_apps", SCOPE_ANY, s_list_apps),
    ("recording_status", SCOPE_ANY, s_recording_status),
    ("start_recording", SCOPE_ANY, s_start_recording),
    ("displays_list", SCOPE_ANY, s_displays_list),
    ("display_capture", SCOPE_ANY, s_display_capture),
    ("windows_list", SCOPE_ANY, s_windows_list),
    ("window_wait", SCOPE_ANY, s_window_wait),
    ("window_control", SCOPE_ANY, s_window_control),
    ("window_to_display", SCOPE_ANY, s_window_to_display),
    ("capture", SCOPE_ANY, s_capture),
    ("locate", SCOPE_ANY, s_locate),
    ("ui_snapshot", SCOPE_ANY, s_ui_snapshot),
    ("ui_wait", SCOPE_ANY, s_ui_wait),
    ("ui_click", SCOPE_ANY, s_ui_click),
    ("ui_set_value", SCOPE_ANY, s_ui_set_value),
    ("wait_change", SCOPE_ANY, s_wait_change),
    ("clipboard_write", SCOPE_ANY, s_clipboard_write),
    ("clipboard_read", SCOPE_ANY, s_clipboard_read),
    ("zoom", SCOPE_ANY, s_zoom),
    ("get_window_state", SCOPE_ANY, s_get_window_state),
    ("run", SCOPE_ANY, s_run),
    ("screensaver", SCOPE_ANY, s_screensaver),
    ("app_launch", SCOPE_ANY, s_app_launch),
    ("click_image", SCOPE_POINTER, s_click_image),
    ("click_at", SCOPE_POINTER, s_click_at),
    ("pointer_move", SCOPE_POINTER, s_pointer_move),
    ("drag", SCOPE_POINTER, s_drag),
    ("scroll", SCOPE_POINTER, s_scroll),
    ("type_text", SCOPE_POINTER, s_type_text),
    ("hotkey", SCOPE_POINTER, s_hotkey),
    ("drag_path", SCOPE_POINTER, s_drag_path),
    ("paste_text", SCOPE_POINTER, s_paste_text),
    ("key_down", SCOPE_POINTER, s_key_down),
    ("key_up", SCOPE_POINTER, s_key_up),
    ("mouse_down", SCOPE_POINTER, s_mouse_down),
    ("mouse_up", SCOPE_POINTER, s_mouse_up),
    ("release_inputs", SCOPE_ANY, s_release_inputs),
    ("stop_recording", SCOPE_ANY, s_stop_recording),
]


def expected_names():
    reference = json.loads(REFERENCE.read_text(encoding="utf-8"))
    names = [tool["name"] for tool in reference] + ["screen_size"]
    for module in CUA_MODULES:
        names += [tool["name"] for tool in json.loads((PARITY / "cua" / f"{module}.json")
                                                     .read_text(encoding="utf-8"))]
    return names


def inventory_problems(served):
    problems = []
    plan_names = [name for name, _, _ in PLAN]
    if len(set(plan_names)) != len(plan_names):
        problems.append("the call plan names a tool more than once")
    if [t for t in served] != expected_names():
        problems.append("tools/list differs from the 27 rsautogui tools, screen_size and the 14 cua tools")
    for name in served:
        if name not in plan_names:
            problems.append(f"tools/list serves {name!r} but the script has no call for it")
    for name in plan_names:
        if name not in served:
            problems.append(f"the script calls {name!r} but tools/list does not serve it")
    if len(served) != 42:
        problems.append(f"tools/list serves {len(served)} tools, expected 42")
    return problems


def clipboard_snapshot(server):
    result = server.call("clipboard_read", {})
    return None if result.get("isError") else clipboard_text(result)


def print_table(records):
    print(f"{'#':>3}  {'tool':<18} {'scope':<8} {'result':<15} {'code':<18} {'ms':>9}  detail")
    for index, record in enumerate(records, 1):
        ms = "-" if record.ms is None else f"{record.ms:.1f}"
        code = record.code or ""
        detail = record.detail.replace("\n", " ")
        if len(detail) > 70:
            detail = detail[:67] + "..."
        print(f"{index:>3}  {record.name:<18} {record.scope:<8} {record.status:<15} "
              f"{code:<18} {ms:>9}  {detail}")


def run_plan(r, records):
    """Runs every planned tool in order; returns the reason the run stopped early, or None."""
    aborted = None
    for name, scope, step in PLAN:
        record = Record(name, scope)
        records.append(record)
        if aborted is not None:
            record.status = "NOT_RUN"
            record.detail = "the run stopped earlier"
            continue
        if scope == SCOPE_POINTER:
            if not r.pointer:
                record.status = "SKIPPED"
                record.detail = "sends input; needs --pointer"
                continue
            r.current = record
            try:
                r.ensure_focus()
            except ServerLost as error:
                record.status = "FAIL"
                record.detail = str(error)
                aborted = str(error)
                continue
            if not r.input_ready:
                record.status = "SKIPPED"
                record.detail = "fixture window could not be focused; input skipped"
                continue
        r.current = record
        try:
            step(r)
            if record.status == "PENDING":
                record.status = "FAIL"
                record.detail = "designated call was not made"
        except ServerLost as error:
            record.status = "FAIL"
            record.detail = str(error)
            aborted = str(error)
        except StepFailed:
            if record.status in ("PENDING", "OK", "EXPECTED_ERROR"):
                record.status = "FAIL"
        except Exception as error:  # a check that could not run counts as a failure
            if record.status != "ERROR":
                record.status = "FAIL"
            record.detail = f"{type(error).__name__}: {error}"
        finally:
            r.current = None
    return aborted


def run(executable, pointer):
    user = native_api()
    original = cursor(user)
    records = []
    problems = []
    aborted = None
    prior_clipboard = None
    fixture = server = None
    with tempfile.TemporaryDirectory(prefix="cppautogui-all-tools-") as temp:
        label = "cppautogui-all-tools-" + uuid.uuid4().hex
        template = os.path.join(temp, "marker.png")
        write_template(template)
        recording_dir = os.path.join(temp, "trajectory")
        try:
            left = (user.GetSystemMetrics(0) - WIN_W) // 2
            top = (user.GetSystemMetrics(1) - WIN_H) // 2
            fixture, info = start_fixture(label, left, top)
            server = Server(executable, os.path.join(temp, "server.log"))
            server.request("initialize", {"protocolVersion": PROTOCOL_VERSION, "capabilities": {},
                                          "clientInfo": {"name": "all-tools-once", "version": "1"}})
            server.notify("notifications/initialized")
            served = [tool["name"] for tool in server.request("tools/list")["tools"]]
            problems = inventory_problems(served)
            if not problems:
                r = Run(server, pointer, label, info["hwnd"], template, recording_dir, left, top)
                r.user = user
                prior_clipboard = clipboard_snapshot(server)
                aborted = run_plan(r, records)
        except (ServerLost, OSError, ValueError, KeyError, RuntimeError) as error:
            aborted = aborted or f"setup failed: {error}"
        finally:
            if server is not None and server.alive():
                try:
                    server.call("release_inputs", {})  # always leave no input held
                except Exception:
                    pass
                if isinstance(prior_clipboard, str):
                    try:
                        server.call("clipboard_write", {"text": prior_clipboard})
                    except Exception:
                        pass
            exit_code = None
            if server is not None:
                exit_code = server.close()
            if fixture is not None:
                stop_process(fixture)
            try:
                user.SetCursorPos(*original)
            except Exception:
                pass
            if exit_code not in (None, 0):
                problems.append(f"server exited with code {exit_code}")
    return report(executable, pointer, records, problems, aborted)


def report(executable, pointer, records, problems, aborted):
    rows = [record.as_dict() for record in records]
    print_table(records)
    skipped = [r["tool"] for r in rows if r["status"] == "SKIPPED"]
    failed = [r["tool"] for r in rows if r["status"] not in ("OK", "EXPECTED_ERROR", "SKIPPED")]
    bad_skips = skipped if pointer else []
    passed = (not problems and aborted is None and not failed and not bad_skips
              and len(rows) == 42 and all(r["status"] != "NOT_RUN" for r in rows))
    summary = {
        "server": str(executable),
        "pointer": pointer,
        "tools_served": 42,
        "rows": len(rows),
        "ok": sum(1 for r in rows if r["status"] == "OK"),
        "expected_errors": [{"tool": r["tool"], "code": r["code"]} for r in rows
                            if r["status"] == "EXPECTED_ERROR"],
        "skipped": skipped,
        "failed": failed,
        "problems": problems,
        "aborted": aborted,
        "passed": passed,
        "results": rows,
    }
    print()
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    return 0 if passed else 1


def main():
    if sys.argv[1:2] == ["--fixture"]:
        return fixture_main(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--pointer", action="store_true",
                        help="also send keyboard, mouse and pointer input to the fixture window")
    options = parser.parse_args()
    if sys.platform != "win32":
        print("all_tools_once: a usable Windows desktop session is required")
        return 1
    return run(options.executable.resolve(strict=True), options.pointer)


if __name__ == "__main__":
    sys.exit(main())
