"""Windows native MCP smoke test. Add --pointer to exercise isolated pointer moves."""

import argparse
import base64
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
import zlib
CUA_DIR = Path(__file__).resolve().parents[1] / "native" / "parity" / "cua"
CUA_TOOLS = [tool["name"] for module in ("input", "clipboard", "observe", "recording")
             for tool in json.loads((CUA_DIR / f"{module}.json").read_text(encoding="utf-8"))]


COLORS = ((221, 46, 68), (33, 131, 222))
POINT_ARGS = {"capture_id": "string", "x": "integer", "y": "integer"}
TOOL_ARGS = {
    "session_status": ({}, set()),
    "cursor_position": ({}, set()),
    "screen_size": ({}, set()),
    "capture": ({"max_width": "integer"}, set()),
    "click_at": (POINT_ARGS, set(POINT_ARGS)),
    "pointer_move": (POINT_ARGS, set(POINT_ARGS)),
    "drag": ({"capture_id": "string", "x1": "integer", "y1": "integer", "x2": "integer", "y2": "integer"},
             {"capture_id", "x1", "y1", "x2", "y2"}),
    "scroll": ({"capture_id": "string", "dx": "integer", "dy": "integer"}, {"capture_id"}),
    "type_text": ({"text": "string"}, {"text"}),
    "hotkey": ({"keys": "array"}, {"keys"}),
    "wait_change": ({"timeout_ms": "integer"}, set()),
    "screensaver": ({"action": "string"}, set()),
    "run": ({"steps": "array"}, {"steps"}),
}


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def native_api():
    user = ctypes.WinDLL("user32", use_last_error=True)
    user.SetProcessDpiAwarenessContext.argtypes = (wintypes.HANDLE,)
    if not user.SetProcessDpiAwarenessContext(-4):
        raise ctypes.WinError(ctypes.get_last_error())
    user.WindowFromPoint.argtypes = (wintypes.POINT,)
    user.WindowFromPoint.restype = wintypes.HWND
    user.GetAncestor.argtypes = (wintypes.HWND, wintypes.UINT)
    user.GetAncestor.restype = wintypes.HWND
    return user


def cursor(user):
    point = wintypes.POINT()
    if not user.GetCursorPos(ctypes.byref(point)):
        raise ctypes.WinError(ctypes.get_last_error())
    return point.x, point.y


def wait_for_idle_cursor(user):
    current = cursor(user)
    changed_at = time.monotonic()
    deadline = changed_at + 5
    while time.monotonic() < deadline:
        time.sleep(0.025)
        position = cursor(user)
        if position != current:
            current = position
            changed_at = time.monotonic()
        elif time.monotonic() - changed_at >= 0.75:
            return current
    raise RuntimeError("Live pointer test needs an idle desktop; cursor is moving")


def window_at(user, point):
    child = user.WindowFromPoint(wintypes.POINT(*point))
    return user.GetAncestor(child, 2)  # GA_ROOT


def fixture():
    import tkinter as tk

    user = native_api()
    root = tk.Tk()
    root.overrideredirect(True)
    root.attributes("-topmost", True)
    width, height = 300, 180
    left = (user.GetSystemMetrics(0) - width) // 2
    top = (user.GetSystemMetrics(1) - height) // 2
    root.geometry(f"{width}x{height}+{left}+{top}")
    canvas = tk.Canvas(root, highlightthickness=0, borderwidth=0)
    canvas.pack(fill="both", expand=True)
    for i, rgb in enumerate(COLORS):
        color = "#{:02x}{:02x}{:02x}".format(*rgb)
        canvas.create_rectangle(i * 150, 0, (i + 1) * 150, height, width=0, fill=color)
    root.update()
    points = [(canvas.winfo_rootx() + x, canvas.winfo_rooty() + 90) for x in (75, 225)]
    hwnd = user.GetAncestor(canvas.winfo_id(), 2)
    print(json.dumps({"points": points, "hwnd": hwnd}), flush=True)
    root.mainloop()


def line_reader(pipe, output):
    try:
        for line in pipe:
            output.put(line)
    finally:
        output.put(None)


def read_line(output, label):
    try:
        line = output.get(timeout=15)
    except queue.Empty as error:
        raise RuntimeError(f"Timed out reading {label}") from error
    require(line is not None, f"{label} closed its output")
    return json.loads(line)


def launch(args, **kwargs):
    process = subprocess.Popen(
        args, stdout=subprocess.PIPE, text=True, encoding="utf-8",
        creationflags=subprocess.CREATE_NO_WINDOW, **kwargs,
    )
    output = queue.Queue()
    threading.Thread(target=line_reader, args=(process.stdout, output), daemon=True).start()
    return process, output


def stop(process):
    if process.poll() is None:
        process.terminate()
        process.wait(timeout=5)


class Client:
    def __init__(self, executable, log_root):
        self.process, self.output = launch(
            [str(executable), "mcp"], stdin=subprocess.PIPE,
            env={**os.environ, "LOCALAPPDATA": str(log_root)},
        )
        self.sequence = 0

    def send(self, method, params=None, notification=False):
        message = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            message["params"] = params
        if not notification:
            self.sequence += 1
            message["id"] = self.sequence
        self.process.stdin.write(json.dumps(message) + "\n")
        self.process.stdin.flush()
        if notification:
            return None
        response = read_line(self.output, method)
        require(response.get("id") == self.sequence, f"Unexpected response to {method}")
        require("result" in response, f"{method} returned JSON-RPC error {response.get('error')!r}")
        return response["result"]

    def call(self, name, arguments=None, *, expect_error=False):
        result = self.send("tools/call", {"name": name, "arguments": arguments or {}})
        require(
            result.get("isError") is expect_error,
            f"{name} returned isError={result.get('isError')!r}, expected {expect_error}",
        )
        return result


def check_schemas(client):
    initialized = client.send("initialize", {
        "protocolVersion": "2025-11-25",
        "capabilities": {},
        "clientInfo": {"name": "visual-sdk-smoke", "version": "1"},
    })
    require(initialized["protocolVersion"] == "2025-11-25", "MCP protocol version mismatch")
    client.send("notifications/initialized", notification=True)
    served = client.send("tools/list")["tools"]
    require(len(served) == 28 + len(CUA_TOOLS) and TOOL_ARGS.keys() <= {tool["name"] for tool in served},
            "tools/list must serve the 27 rsautogui tools, screen_size and the cua extensions")
    # The 0.3.2 argument shapes below stay accepted; they are validated against this catalog.
    tools = json.loads((Path(__file__).resolve().parents[1] / "native" / "tools.json").read_text(encoding="utf-8"))
    require({tool["name"] for tool in tools} == TOOL_ARGS.keys() and len(tools) == 13, "legacy tool inventory changed")
    schemas = {}
    for tool in tools:
        schema = tool.get("inputSchema")
        name = tool["name"]
        require(isinstance(schema, dict) and schema.get("type") == "object", f"{name} missing object inputSchema")
        properties = schema.get("properties", {})
        required = schema.get("required", [])
        require(isinstance(properties, dict), f"{name} properties must be an object")
        require(isinstance(required, list), f"{name} required must be an array")
        require(all(isinstance(value, dict) for value in properties.values()), f"{name} has malformed properties")
        expected_properties, expected_required = TOOL_ARGS[name]
        require({field: value.get("type") for field, value in properties.items()} == expected_properties,
                f"{name} property names or types differ")
        require(set(required) == expected_required, f"{name} required fields differ")
        require(schema.get("additionalProperties") is False, f"{name} accepts unadvertised fields")
        schemas[name] = schema
    capture_width = schemas["capture"]["properties"]["max_width"]
    require(capture_width.get("minimum") == 256 and capture_width.get("maximum") == 16384, "capture max_width bounds differ")
    steps = schemas["run"]["properties"]["steps"]
    require(steps.get("minItems") == 1 and steps.get("maxItems") == 8, "run step bounds differ")
    require(set(steps["items"]["properties"]["tool"]["enum"]) == TOOL_ARGS.keys(), "run tool enum differs")


def paeth(left, above, corner):
    pivot = left + above - corner
    return min((left, above, corner), key=lambda value: abs(pivot - value))


def decode_png(data, expected_size, samples):
    require(data.startswith(b"\x89PNG\r\n\x1a\n"), "MCP image has an invalid PNG signature")
    width = height = channels = 0
    compressed = []
    offset = 8
    while offset < len(data):
        length, kind = struct.unpack_from(">I4s", data, offset)
        payload = data[offset + 8:offset + 8 + length]
        crc, = struct.unpack_from(">I", data, offset + 8 + length)
        require(zlib.crc32(kind + payload) == crc, f"PNG {kind!r} CRC mismatch")
        offset += length + 12
        if kind == b"IHDR":
            width, height, bits, color, compression, filtering, interlace = struct.unpack(">IIBBBBB", payload)
            require((width, height) == expected_size, "PNG dimensions differ from MCP metadata")
            require((bits, compression, filtering, interlace) == (8, 0, 0, 0) and color in (2, 6), "Expected non-interlaced RGB or RGBA PNG")
            channels = 3 if color == 2 else 4
        elif kind == b"IDAT":
            compressed.append(payload)
        elif kind == b"IEND":
            break
    require(channels > 0 and kind == b"IEND" and offset == len(data), "PNG chunks are incomplete")
    row_bytes = width * channels
    expected_bytes = height * (row_bytes + 1)
    decoder = zlib.decompressobj()
    raw = decoder.decompress(b"".join(compressed), expected_bytes + 1)
    require(len(raw) == expected_bytes and decoder.eof, "PNG scanline size differs from IHDR")
    wanted = {y for _, y in samples}
    rows = {}
    prior = bytearray(row_bytes)
    for y in range(max(wanted) + 1):
        start = y * (row_bytes + 1)
        filter_id = raw[start]
        row = bytearray(raw[start + 1:start + row_bytes + 1])
        require(filter_id <= 4, f"Invalid PNG filter {filter_id}")
        if filter_id:
            for i, value in enumerate(row):
                left = row[i - channels] if i >= channels else 0
                above = prior[i]
                corner = prior[i - channels] if i >= channels else 0
                predictor = (left, above, (left + above) // 2)
                row[i] = (value + (predictor[filter_id - 1] if filter_id < 4 else paeth(left, above, corner))) & 255
        if y in wanted:
            rows[y] = row
        prior = row
    return [tuple(rows[y][x * channels:x * channels + 3]) for x, y in samples]


def verify_capture(client, dimensions, points, max_width=None):
    args = {} if max_width is None else {"max_width": max_width}
    started = time.perf_counter()
    response = client.call("capture", args)
    latency_ms = (time.perf_counter() - started) * 1000
    metadata = response["structuredContent"]
    require(isinstance(metadata.get("capture_id"), str) and metadata["capture_id"], "Missing capture proof")
    require(metadata.get("single_use") is True, "Capture proof is not single-use")
    require(metadata.get("expires_in_seconds") == 60, "Unexpected capture proof lifetime")
    require(metadata.get("region") == {
        "left": 0, "top": 0, "width": dimensions[0], "height": dimensions[1],
    }, "Capture region does not match the primary monitor")
    target_width = dimensions[0] if max_width is None else min(dimensions[0], max_width)
    require(metadata.get("scale") == target_width / dimensions[0], "Capture scale metadata does not match image")
    image = metadata["image"]
    expected_height = (dimensions[1] * target_width * 2 + dimensions[0]) // (2 * dimensions[0])
    expected_size = (target_width, expected_height)
    require((image["width"], image["height"]) == expected_size, "Unexpected full or scaled capture dimensions")
    blocks = [item for item in response["content"] if item.get("type") == "image"]
    require(len(blocks) == 1 and blocks[0].get("mimeType") == "image/png", "Expected one PNG MCP content block")
    pixels = [(x * target_width // dimensions[0], y * expected_height // dimensions[1]) for x, y in points]
    png = base64.b64decode(blocks[0]["data"], validate=True)
    actual = decode_png(png, expected_size, pixels)
    require(actual == list(COLORS), f"Capture fixture colors differ: {actual!r}")
    print(f"PNG {target_width}x{expected_height}: {len(png)} bytes, {latency_ms:.1f} ms MCP round trip")
    return metadata, pixels


def verify_pointer(client, user, hwnd, points, dimensions, metadata, pixels):
    original = wait_for_idle_cursor(user)
    proof = metadata["capture_id"]
    moved_to = None
    try:
        require(all(window_at(user, point) == hwnd for point in points), "Fixture lost its safe pointer targets")
        client.call(
            "pointer_move",
            {"capture_id": proof, "x": metadata["image"]["width"], "y": pixels[0][1]},
            expect_error=True,
        )
        require(cursor(user) == original, "Out-of-bounds pointer_move changed the cursor")
        client.call("pointer_move", {"capture_id": proof, "x": pixels[0][0], "y": pixels[0][1]}, expect_error=True)
        require(cursor(user) == original, "A proof spent on an invalid point changed the cursor")

        fresh, pixels = verify_capture(client, dimensions, points, metadata["image"]["width"])
        require(fresh["capture_id"] != proof, "Fresh capture reused a spent proof")
        proof = fresh["capture_id"]
        require(window_at(user, points[0]) == hwnd, "Fixture is obstructed")
        require(cursor(user) == original, "External cursor motion before the fixture move; retry hands-off")
        client.call("pointer_move", {"capture_id": proof, "x": pixels[0][0], "y": pixels[0][1]})
        moved_to = cursor(user)
        require(window_at(user, moved_to) == hwnd, "Scaled pointer routing did not land inside fixture")
        require(all(abs(actual - expected) <= 3 for actual, expected in zip(moved_to, points[0])),
                f"Scaled pointer routing moved from {original} to {moved_to}; expected near {points[0]}")
        require(window_at(user, points[1]) == hwnd, "Fixture is obstructed")
        client.call("pointer_move", {"capture_id": proof, "x": pixels[1][0], "y": pixels[1][1]}, expect_error=True)
        require(cursor(user) == moved_to, "Reused capture proof changed the cursor")
    finally:
        current = cursor(user)
        at_fixture_target = any(
            abs(current[0] - point[0]) <= 3 and abs(current[1] - point[1]) <= 3
            for point in points
        )
        if current != original and (at_fixture_target or current == moved_to) and window_at(user, current) == hwnd:
            if not user.SetCursorPos(*original):
                raise ctypes.WinError(ctypes.get_last_error())


def run(executable, allow_pointer):
    user = native_api()
    with tempfile.TemporaryDirectory(prefix="cppautogui-visual-smoke-") as log_root:
        client = Client(executable, log_root)
        window = None
        try:
            check_schemas(client)
            window, ready = launch([sys.executable, __file__, "--fixture"])
            fixture_info = read_line(ready, "test fixture")
            points = [tuple(point) for point in fixture_info["points"]]
            hwnd = fixture_info["hwnd"]
            require(all(window_at(user, point) == hwnd for point in points), "The fixture is hidden by another window")
            size = client.call("screen_size")["structuredContent"]
            dimensions = (user.GetSystemMetrics(0), user.GetSystemMetrics(1))
            require((size["width"], size["height"]) == dimensions, "MCP and Windows physical display sizes differ")
            require(dimensions[0] >= 512 and dimensions[1] >= 300, "Test requires a desktop at least 512x300")
            batch = client.call("run", {"steps": [
                {"tool": "screen_size"}, {"tool": "session_status"},
            ]})["structuredContent"]["results"]
            require(batch[0] == size, "Read-only batch screen size differs")
            require(batch[1]["run_depth"] == 1 and batch[1]["has_capture_proof"] is False,
                    "Incorrect read-only batch session state")
            initial = cursor(user)
            position = client.call("cursor_position")["structuredContent"]
            require(initial == cursor(user), "Cursor moved during the position check; retry hands-off")
            require((position["x"], position["y"]) == initial, "MCP and native cursor positions differ")
            full, _ = verify_capture(client, dimensions, points)
            scaled, pixels = verify_capture(client, dimensions, points, min(16384, dimensions[0] // 2))
            require(full["capture_id"] != scaled["capture_id"], "Capture proofs were reused")
            require(client.call("session_status")["structuredContent"]["has_capture_proof"] is True,
                    "Capture proof is missing from session state")
            if allow_pointer:
                verify_pointer(client, user, hwnd, points, dimensions, scaled, pixels)
            print(f"Verified 13 tool schemas, native screen/cursor, full/scaled PNG and RGB pixels"
                  f"; pointer movement {'passed' if allow_pointer else 'skipped'}")
        finally:
            if window is not None:
                stop(window)
            stop(client.process)


if __name__ == "__main__":
    if sys.argv[1:] == ["--fixture"]:
        fixture()
    else:
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("executable", type=Path)
        parser.add_argument("--pointer", action="store_true", help="allow pointer moves only into the test fixture")
        options = parser.parse_args()
        require(sys.platform == "win32", "A usable Windows desktop session is required")
        run(options.executable.resolve(strict=True), options.pointer)
