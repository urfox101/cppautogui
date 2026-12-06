"""Check foreground activation and the stop chord on an isolated Windows desktop."""

import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import uuid
from unittest.mock import patch

from visual_mcp_smoke import Client, cursor, launch, native_api, read_line, require, stop


def fixture(title, offset):
    import tkinter as tk

    user = native_api()
    app = tk.Tk()
    app.title(title)
    x = user.GetSystemMetrics(0) // 2 + offset
    y = user.GetSystemMetrics(1) // 2 - 60
    app.geometry(f"220x120+{x}+{y}")
    entry = tk.Entry(app)
    entry.pack()
    entry.focus_set()
    app.update()
    hwnd = user.GetAncestor(app.winfo_id(), 2)  # GA_ROOT
    print(json.dumps({"title": title, "hwnd": hwnd, "point": [x + 60, y + 60]}), flush=True)
    app.mainloop()


class KeyInput(ctypes.Structure):
    _fields_ = [
        ("vk", wintypes.WORD), ("scan", wintypes.WORD), ("flags", wintypes.DWORD),
        ("time", wintypes.DWORD), ("extra", ctypes.c_size_t),
    ]


class MouseInput(ctypes.Structure):
    _fields_ = [
        ("dx", wintypes.LONG), ("dy", wintypes.LONG), ("data", wintypes.DWORD),
        ("flags", wintypes.DWORD), ("time", wintypes.DWORD), ("extra", ctypes.c_size_t),
    ]


class InputData(ctypes.Union):
    _fields_ = [("key", KeyInput), ("mouse", MouseInput)]


class Input(ctypes.Structure):
    _fields_ = [("kind", wintypes.DWORD), ("data", InputData)]


def emergency_stop(user):
    user.SendInput.argtypes = (wintypes.UINT, ctypes.POINTER(Input), ctypes.c_int)
    user.SendInput.restype = wintypes.UINT

    def send(keys, flags):
        events = (Input * len(keys))()
        for event, key in zip(events, keys):
            event.kind = 1  # INPUT_KEYBOARD
            event.data.key = KeyInput(key, 0, flags, 0, 0)
        return user.SendInput(len(events), events, ctypes.sizeof(Input))

    keys = (0x11, 0x12, 0x7B)  # Ctrl+Alt+F12
    try:
        require(send(keys, 0) == len(keys), "could not send the fixture's stop chord")
        time.sleep(0.15)
    finally:
        require(send(keys[::-1], 2) == len(keys), "could not release the fixture's stop chord")


def release_key(user, vk):
    event = (Input * 1)()
    event[0].kind = 1  # INPUT_KEYBOARD
    event[0].data.key = KeyInput(vk, 0, 2, 0, 0)  # KEYEVENTF_KEYUP
    user.SendInput(1, event, ctypes.sizeof(Input))


def run(executable):
    user = native_api()
    user.GetForegroundWindow.restype = wintypes.HWND
    original = cursor(user)
    apps = []
    label = "cppautogui-fixture-" + uuid.uuid4().hex
    try:
        for index, offset in enumerate((-230, 10)):
            app, output = launch([sys.executable, __file__, "--fixture", label + str(index), str(offset)],
                                 stdin=subprocess.DEVNULL)
            apps.append(app)
            if index == 0:
                first = read_line(output, "first test window")
            else:
                second = read_line(output, "second test window")
        require(user.SetCursorPos(*first["point"]) != 0, "could not move off the fail-safe corner")

        with tempfile.TemporaryDirectory(prefix="cppautogui-desktop-") as temporary:
            with patch.dict(os.environ, {"AUTOGUI_OVERLAY": "0", "AUTOGUI_ACTION_LOG": "0"}):
                client = Client(executable, temporary)
            try:
                client.send("initialize")
                client.send("notifications/initialized", notification=True)
                listing = client.call("windows_list", {"title": label})["structuredContent"]["windows"]
                refs = {item["title"]: item["target"] for item in listing}
                client.call("window_control", {"target": refs[second["title"]], "action": "activate"})
                require(user.GetForegroundWindow() == second["hwnd"], "fixture must start in foreground")
                target = {"target": refs[first["title"]]}
                client.call("capture", target | {"max_width": 256})
                require(user.GetForegroundWindow() == first["hwnd"], "capture failed to activate its target")

                chord = {"keys": ["ctrl", "alt", "f12"]}
                for arguments, code in ((chord, "permission_denied"),
                                        (target | chord, "invalid_argument")):
                    result = client.call("hotkey", arguments, expect_error=True)
                    actual = result["structuredContent"]["code"]
                    require(actual == code, f"reserved chord returned {actual!r}, expected {code!r}")
                require(user.GetForegroundWindow() == first["hwnd"], "test window lost foreground")
                # A held key must be released by the stop chord itself, with no
                # further MCP call (the server's stop watcher thread).
                user.GetAsyncKeyState.argtypes = (ctypes.c_int,)
                user.GetAsyncKeyState.restype = ctypes.c_short
                shift_down = lambda: bool(user.GetAsyncKeyState(0x10) & 0x8000)  # VK_SHIFT
                held = client.call("key_down", target | {"key": "shift"})["structuredContent"]
                require(held["held_keys"] == ["shift"] and shift_down(), "key_down did not hold shift")
                emergency_stop(user)
                deadline = time.monotonic() + 0.5
                while shift_down() and time.monotonic() < deadline:
                    time.sleep(0.01)
                released = not shift_down()
                if not released:
                    release_key(user, 0x10)  # leave the runner usable
                require(released, "the stop chord did not release the held shift within 500 ms")
                for name, arguments in (
                    ("type_text", {"text": "fixture"}),
                    ("type_text", target | {"text": "fixture"}),
                    ("window_control", {"target": refs[second["title"]], "action": "activate"}),
                    ("click_at", {"capture_id": "unused", "x": 0, "y": 0}),
                    ("run", {"steps": [{"tool": "type_text", "text": "fixture"}]}),
                ):
                    result = client.call(name, arguments, expect_error=True)
                    require(result["structuredContent"]["code"] == "stopped",
                            f"{name} did not honor the stop latch")
                client.call("session_status")
                client.call("windows_list", {"title": label})
                require(user.GetForegroundWindow() == first["hwnd"], "a stopped call took focus")
            finally:
                client.process.stdin.close()
                try:
                    require(client.process.wait(timeout=5) == 0, "MCP server did not exit cleanly")
                finally:
                    stop(client.process)
                    client.process.stdout.close()
    finally:
        for app in apps:
            stop(app)
            app.stdout.close()
        user.SetCursorPos(*original)
    print("foreground activation, both MCP stop paths and stop-chord key release: ok")


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "--fixture":
        fixture(sys.argv[2], int(sys.argv[3]))
    else:
        run(Path(sys.argv[1]).resolve(strict=True))
