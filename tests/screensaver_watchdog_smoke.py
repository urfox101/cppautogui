"""Test the managed pause entry point and optional isolated Windows recovery.

The default checks use an already closed lease. Only --live changes the
screensaver state, and it restores the isolated runner's original state.
"""

import argparse
from contextlib import contextmanager
import ctypes
from ctypes import wintypes
import msvcrt
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
from unittest.mock import patch

from parity_mcp_smoke import Client, require


HELPER = "--screensaver-pause-helper"
SPI_GETSCREENSAVEACTIVE = 0x0010
SPI_SETSCREENSAVEACTIVE = 0x0011

system_parameters = ctypes.WinDLL("user32", use_last_error=True).SystemParametersInfoW
system_parameters.argtypes = [
    wintypes.UINT, wintypes.UINT, wintypes.LPVOID, wintypes.UINT,
]
system_parameters.restype = wintypes.BOOL

peek_pipe = ctypes.WinDLL("kernel32", use_last_error=True).PeekNamedPipe
peek_pipe.argtypes = [
    wintypes.HANDLE, wintypes.LPVOID, wintypes.DWORD,
    wintypes.LPDWORD, wintypes.LPDWORD, wintypes.LPDWORD,
]
peek_pipe.restype = wintypes.BOOL


def active():
    value = wintypes.BOOL()
    if not system_parameters(SPI_GETSCREENSAVEACTIVE, 0, ctypes.byref(value), 0):
        raise ctypes.WinError(ctypes.get_last_error())
    return bool(value.value)


def set_active(value):
    if not system_parameters(SPI_SETSCREENSAVEACTIVE, value, None, 0):
        raise ctypes.WinError(ctypes.get_last_error())
    require(active() == value, "Windows rejected the runner's screensaver state change")


def run_closed_lease(executable, duration):
    lease_read, lease_write = os.pipe()
    report_read, report_write = os.pipe()
    with (
        os.fdopen(lease_read, "rb") as closed_lease,
        os.fdopen(lease_write, "wb") as lease_writer,
        os.fdopen(report_read, "rb") as report,
        os.fdopen(report_write, "wb") as child_report,
    ):
        lease_writer.close()
        handles = [msvcrt.get_osfhandle(endpoint.fileno())
                   for endpoint in (closed_lease, child_report)]
        for handle in handles:
            os.set_handle_inheritable(handle, True)
        startup = subprocess.STARTUPINFO(lpAttributeList={"handle_list": handles})
        with subprocess.Popen(
            [str(executable), HELPER, duration, *map(str, handles)],
            startupinfo=startup, creationflags=subprocess.CREATE_NO_WINDOW,
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        ) as child:
            child_report.close()
            try:
                stdout, stderr = child.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait(timeout=5)
                raise
            require(not stdout and not stderr, "helper wrote to an inherited stdio stream")
            return child.returncode, report.read()


def check_closed_lease(executable, journal):
    code, report = run_closed_lease(executable, "900")
    require(code == 0 and not report, "an already closed lease must never publish readiness")
    require(not list(journal.glob("screensaver-pause-*.state")),
            "a closed lease must not create a recovery journal")
    code, report = run_closed_lease(executable, "86401")
    require(code == 1 and b"use screensaver status" in report,
            "invalid helper arguments must fail through the private pipe")


def eventually(predicate, message, timeout=5):
    deadline = time.monotonic() + timeout
    while not predicate():
        if time.monotonic() >= deadline:
            raise AssertionError(message)
        time.sleep(0.02)


def mcp_eof(process):
    stream = msvcrt.get_osfhandle(process.stdout.fileno())
    if peek_pipe(stream, None, 0, None, None, None):
        return False
    error = ctypes.get_last_error()
    if error in (109, 232, 233):  # broken, closing, or disconnected pipe
        return True
    raise ctypes.WinError(error)


@contextmanager
def connection(executable):
    client = Client(executable)
    try:
        yield client
    finally:
        process = client.process
        try:
            if process.poll() is None:
                try:
                    client.close()
                except BaseException:
                    process.kill()
                    process.wait(timeout=5)
                    raise
        finally:
            process.stdin.close()
            process.stdout.close()


def status(observer):
    result = observer.ok("screensaver", {"action": "status"})
    return result["structuredContent"]["status_text"]


def check_recovery(executable, journal):
    original = active()
    with connection(executable) as observer:
        require("Tool pause: not active" in status(observer), "runner must start without an active pause")
        try:
            if not original:
                set_active(True)

            for mode in ("disconnect", "kill", "peer resume", "timer"):
                with connection(executable) as owner:
                    lease = owner.ok("screensaver", {
                        "action": "pause", "seconds": 3 if mode == "timer" else 30,
                    })["structuredContent"]
                    require(lease["paused"] is True, f"{mode}: helper did not report readiness")
                    require(not active(), f"{mode}: pause was acknowledged before the state changed")
                    require(len(list(journal.glob("screensaver-pause-*.state"))) == 1,
                            f"{mode}: expected one durable journal while paused")
                    if mode == "disconnect":
                        competing = observer.call("screensaver", {"action": "pause", "seconds": 5})
                        require(competing["isError"] is True and not active(),
                                "a second connection must leave the first pause in place")
                        owner.close()
                        eventually(lambda: mcp_eof(owner.process), "MCP stdout stayed open after exit")
                    elif mode == "kill":
                        owner.process.kill()  # Windows TerminateProcess, never an orderly shutdown.
                        require(owner.process.wait(timeout=5) != 0, "forced exit should be nonzero")
                        eventually(lambda: mcp_eof(owner.process), "MCP stdout stayed open after death")
                    elif mode == "peer resume":
                        observer.ok("screensaver", {"action": "resume"})

                    eventually(lambda: active() and not list(journal.glob("screensaver-pause-*.state"))
                               and "Tool pause: not active" in status(observer),
                               f"{mode}: helper did not finish and restore the state")
                    print(f"screensaver {mode}: ok")
        finally:
            try:
                if list(journal.glob("screensaver-pause-*.state")):
                    observer.ok("screensaver", {"action": "resume"})
            finally:
                if active() != original:
                    set_active(original)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--live", action="store_true",
                        help="also verify actual Windows state changes on an isolated runner")
    options = parser.parse_args()
    executable = options.executable.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="cppautogui-watchdog-") as temp:
        test_root = Path(temp)
        journal = test_root / "autogui"
        with patch.dict(os.environ, {"LOCALAPPDATA": temp, "AUTOGUI_LANG": "en",
                                     "AUTOGUI_OVERLAY": "0", "AUTOGUI_ACTION_LOG": "0"}):
            check_closed_lease(executable, journal)
            print("screensaver helper pipe validation: ok")
            if options.live:
                # Exercise the actual self-launch from a path that needs Unicode and quoting.
                copied = test_root / "\u8def\u5f91 with spaces" / executable.name
                copied.parent.mkdir()
                shutil.copy2(executable, copied)
                check_recovery(copied, journal)


if __name__ == "__main__":
    main()
