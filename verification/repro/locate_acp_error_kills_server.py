"""A non-UTF-8 error message terminates the whole MCP server.

native/parity/locate_tools.cpp os_error_text() builds the message with
FormatMessageA (system ANSI code page, line 425). On a Windows whose ANSI code
page is not UTF-8 (for example CP950/CP936/CP932) the text of
ERROR_FILE_NOT_FOUND is not valid UTF-8. It flows through
parity::error_result -> json -> `response->dump()` in main.cpp serve(), which
is not inside a try block: nlohmann::json::dump() throws type_error.316,
main()'s catch prints it to stderr and returns 1. The client gets no reply and
the server is gone.

The probe sends `locate` with a template path that does not exist, then a
`ping` that must still be answered by a healthy server.
No window is touched: the call fails in check_template_file_size().

usage: python locate_acp_error_kills_server.py path/to/cppautogui-control.exe
"""
import ctypes
import json
import os
import subprocess
import sys
import tempfile

EXE = sys.argv[1]
print("ANSI code page (GetACP):", ctypes.windll.kernel32.GetACP(),
      "| UI language:", hex(ctypes.windll.kernel32.GetUserDefaultUILanguage()))


def line(obj):
    return (json.dumps(obj) + "\n").encode()


def probe(label, template_for, tool="locate", args_for=None):
  with tempfile.TemporaryDirectory() as local:
    missing = template_for(local)
    payload = b"".join([
        line({"jsonrpc": "2.0", "id": 1, "method": "initialize",
              "params": {"protocolVersion": "2025-11-25", "capabilities": {},
                         "clientInfo": {"name": "probe", "version": "0"}}}),
        line({"jsonrpc": "2.0", "method": "notifications/initialized"}),
        line({"jsonrpc": "2.0", "id": 2, "method": "tools/call",
              "params": {"name": tool, "arguments": (args_for(missing) if args_for else
                                                   {"target": "w1-0", "template": missing})}}),
        line({"jsonrpc": "2.0", "id": 3, "method": "ping"}),
    ])
    env = dict(os.environ, LOCALAPPDATA=local, AUTOGUI_OVERLAY="0", AUTOGUI_ACTION_LOG="0")
    p = subprocess.run([EXE, "mcp"], input=payload, capture_output=True, env=env, timeout=60)
  replies = [json.loads(x) for x in p.stdout.decode().splitlines() if x.strip()]
  print(f"--- {label}")
  print("exit code           :", p.returncode)
  print("stdout replies ids  :", [r.get("id") for r in replies], "(expected [1, 2, 3])")
  print("stderr              :", p.stderr.decode("utf-8", "backslashreplace").strip())


probe("control: relative path, ASCII error text", lambda local: "relative.png")
probe("failing: absolute path that does not exist, ANSI FormatMessageA text",
      lambda local: os.path.join(local, "does_not_exist.png"))


def unused_drive():
    import string
    used = {d[0].upper() for d in os.listdrives()} if hasattr(os, "listdrives") else set()
    for letter in reversed(string.ascii_uppercase):
        if letter not in used and not os.path.exists(letter + ":\\"):
            return letter
    raise SystemExit("no free drive letter")


# Other narrow-text sources (std::error_code::message() in cua_recording.cpp:296) were tried as
# well; with this toolchain that text is ASCII, so only FormatMessageA is confirmed. No directory
# is created because the drive does not exist.
probe("control (2): start_recording on an absent drive (message survives; not an ANSI string here)",
      lambda local: unused_drive() + ":\\autogui-probe\\run1", tool="start_recording",
      args_for=lambda d: {"directory": d})
