"""Verify the Windows MCP notice without sending input or taking a desktop capture."""

import argparse
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import sys
import tempfile
import time
from unittest.mock import patch

from visual_mcp_smoke import Client, native_api, require, stop


NOTICE_CLASS = "CppAutoGuiComputerUseNotice"
NOTICE_TIMEOUT = 15.0


def notice_window(user, pid):
    hwnd = None
    while hwnd := user.FindWindowExW(None, hwnd, NOTICE_CLASS, None):
        owner = wintypes.DWORD()
        user.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == pid:
            return hwnd
    return None


def wait_for(predicate, timeout, message):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if result := predicate():
            return result
        time.sleep(0.02)
    raise AssertionError(message)


def run(executable):
    user = native_api()
    user.FindWindowExW.argtypes = (
        wintypes.HWND, wintypes.HWND, wintypes.LPCWSTR, wintypes.LPCWSTR,
    )
    user.FindWindowExW.restype = wintypes.HWND
    user.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
    user.IsWindowVisible.argtypes = (wintypes.HWND,)
    user.GetForegroundWindow.restype = wintypes.HWND
    user.GetWindowRect.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.RECT))
    user.GetWindowDisplayAffinity.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))

    with tempfile.TemporaryDirectory(prefix="cppautogui-notice-") as temporary:
        local_data = Path(temporary)
        settings = local_data / "AutoGui" / "settings.json"
        settings.parent.mkdir()

        def allow_notice(overlay):
            settings.write_text(json.dumps({"overlay": overlay}), encoding="utf-8")

        allow_notice(False)
        with patch.dict(os.environ, {"AUTOGUI_ACTION_LOG": "0"}):
            os.environ.pop("AUTOGUI_OVERLAY", None)
            client = Client(executable, local_data)

        def window():
            return notice_window(user, client.process.pid)

        def visible():
            hwnd = window()
            return hwnd if hwnd and user.IsWindowVisible(hwnd) else None

        try:
            client.send("initialize", {
                "protocolVersion": "2025-11-25",
                "capabilities": {},
                "clientInfo": {"name": "action-notice-smoke", "version": "1"},
            })
            client.send("notifications/initialized", notification=True)
            client.call("session_status")
            require(window() is None, "disabled setting must avoid creating a notice window")

            foreground = user.GetForegroundWindow()
            allow_notice(True)
            client.call("screen_size")
            hwnd = wait_for(visible, 3, "enabling the notice must apply to the next tool call")
            require(user.GetForegroundWindow() == foreground, "notice took focus")
            rect = wintypes.RECT()
            require(user.GetWindowRect(hwnd, ctypes.byref(rect)), "notice has no rectangle")
            center = wintypes.POINT((rect.left + rect.right) // 2, (rect.top + rect.bottom) // 2)
            require(user.WindowFromPoint(center) != hwnd, "notice obstructs desktop hit tests")
            affinity = wintypes.DWORD()
            require(user.GetWindowDisplayAffinity(hwnd, ctypes.byref(affinity)) and affinity.value == 0x11,
                    "notice must use capture exclusion")
            listed = client.call("windows_list")["structuredContent"]["windows"]
            require(all(item["class"] != NOTICE_CLASS for item in listed),
                    "desktop automation exposed the notice as a target")

            start = time.monotonic()
            wait_for(lambda: not visible(), NOTICE_TIMEOUT + 3, "idle notice was left visible")
            require(time.monotonic() - start >= NOTICE_TIMEOUT - 1,
                    "notice disappeared before its idle grace period")

            client.call("session_status")
            wait_for(visible, 3, "next parity tool call must show the notice again")
            allow_notice(False)
            client.call("screen_size")
            wait_for(lambda: not visible(), 1, "disabling the notice must hide a lingering notice")

            allow_notice(True)
            client.call("session_status")
            wait_for(visible, 3, "re-enabled notice did not appear")
            client.process.stdin.close()
            require(client.process.wait(timeout=5) == 0, "MCP server shutdown failed")
            require(window() is None, "MCP server shutdown left a notice window")
        finally:
            stop(client.process)
            client.process.stdin.close()
            client.process.stdout.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    arguments = parser.parse_args()
    require(sys.platform == "win32", "A Windows desktop session is required")
    run(arguments.executable.resolve(strict=True))
    print("action notice smoke: ok")
