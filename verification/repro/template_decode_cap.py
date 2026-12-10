"""The 4-megapixel template cap is enforced only after the image is decoded.

native/parity/locate_tools.cpp call_locate():
    check_template_file_size(path);                 // file bytes only (32 MiB)
    const Screenshot needle = scaled_template(...); // decodes + allocates by IHDR size
    check_template_pixels(needle);                  // 4 MP cap, too late
    const autogui::Window window = session.target(a.target);

So a few-kilobyte PNG that declares W x H pixels forces roughly
W*H*(4 + 3 + 3) bytes of allocations before the cap rejects it. The probe
sends `locate` with a stale target ("w1-0"): the call fails at
session.target() with no window activation, focus change or input.

usage: python template_decode_cap.py path/to/cppautogui-control.exe [side]
"""
import ctypes
import json
import os
import struct
import subprocess
import sys
import tempfile
import zlib
from ctypes import wintypes

EXE = sys.argv[1]
SIDE = int(sys.argv[2]) if len(sys.argv) > 2 else 6000  # 36 MP declared, 36 KB file


def chunk(kind, data):
    body = kind + data
    return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)


def png(side):
    rows = (b"\x00" + b"\x00" * side) * side  # 8-bit gray, filter 0, all black
    ihdr = struct.pack(">IIBBBBB", side, side, 8, 0, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
            + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))


class Counters(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD),
                ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
                ("QuotaPeakPagedPoolUsage", ctypes.c_size_t), ("QuotaPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t), ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                ("PagefileUsage", ctypes.c_size_t), ("PeakPagefileUsage", ctypes.c_size_t)]


def peak_working_set(proc):
    c = Counters()
    c.cb = ctypes.sizeof(c)
    handle = wintypes.HANDLE(int(proc._handle))
    ok = ctypes.windll.psapi.GetProcessMemoryInfo(handle, ctypes.byref(c), c.cb)
    assert ok, ctypes.WinError()
    return c.PeakWorkingSetSize


with tempfile.TemporaryDirectory() as local:
    path = os.path.join(local, "huge_dims.png")
    data = png(SIDE)
    open(path, "wb").write(data)
    env = dict(os.environ, LOCALAPPDATA=local, AUTOGUI_OVERLAY="0", AUTOGUI_ACTION_LOG="0")
    proc = subprocess.Popen([EXE, "mcp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)

    def send(obj):
        proc.stdin.write((json.dumps(obj) + "\n").encode())
        proc.stdin.flush()

    send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
          "params": {"protocolVersion": "2025-11-25", "capabilities": {},
                     "clientInfo": {"name": "probe", "version": "0"}}})
    proc.stdout.readline()
    send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    # Warm the session first (relative path: fails early with an ASCII error).
    send({"jsonrpc": "2.0", "id": 2, "method": "tools/call",
          "params": {"name": "locate", "arguments": {"target": "w1-0", "template": "relative.png"}}})
    proc.stdout.readline()
    before = peak_working_set(proc)
    send({"jsonrpc": "2.0", "id": 3, "method": "tools/call",
          "params": {"name": "locate", "arguments": {"target": "w1-0", "template": path}}})
    reply = json.loads(proc.stdout.readline())
    after = peak_working_set(proc)
    proc.stdin.close()
    proc.wait(timeout=30)

content = reply["result"]
print(f"png file bytes       : {len(data):,}")
print(f"declared pixels      : {SIDE}x{SIDE} = {SIDE * SIDE:,} (cap kMaxTemplatePixels = 4,194,304)")
print(f"server reply         : isError={content['isError']} message={content['content'][0]['text']!r}")
print(f"peak working set     : {before / 2**20:,.0f} MiB -> {after / 2**20:,.0f} MiB "
      f"(+{(after - before) / 2**20:,.0f} MiB, {(after - before) / len(data):,.0f}x the file size)")
