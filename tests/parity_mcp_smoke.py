"""Exercise the rsautogui tool contract through the native MCP server.

Only read-only tools and argument errors are used, so the test never moves
the pointer, presses a key, changes focus or touches the clipboard.
"""

import argparse
import base64
import json
from pathlib import Path
import subprocess
import sys

CUA_DIR = Path(__file__).resolve().parents[1] / "native" / "parity" / "cua"
CUA_TOOLS = [tool["name"] for module in ("input", "clipboard", "observe", "recording")
             for tool in json.loads((CUA_DIR / f"{module}.json").read_text(encoding="utf-8"))]
REFERENCE = Path(__file__).resolve().parents[1] / "native" / "parity" / "rsautogui_tools.json"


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
                                    "clientInfo": {"name": "parity-smoke", "version": "1"}})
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

    def error(self, name, arguments, code):
        result = self.call(name, arguments)
        require(result["isError"] is True, f"{name} should have failed")
        structured = result["structuredContent"]
        require(structured["code"] == code, f"{name}: expected {code}, got {structured}")
        return structured

    def close(self):
        self.process.stdin.close()
        require(self.process.wait(timeout=10) == 0, "server exited with an error")


def png_size(result):
    images = [block for block in result["content"] if block["type"] == "image"]
    require(len(images) == 1 and images[0]["mimeType"] == "image/png", "expected one PNG block")
    data = base64.b64decode(images[0]["data"])
    require(data[:8] == b"\x89PNG\r\n\x1a\n", "image block is not a PNG")
    return int.from_bytes(data[16:20], "big"), int.from_bytes(data[20:24], "big")


def check_pointer(client):
    """Moves the real pointer through a display proof (rsautogui route)."""
    primary = next(d for d in client.ok("displays_list")["structuredContent"]["displays"]
                   if d["primary"])
    capture = client.ok("display_capture", {"display": primary["display"], "max_width": 512})
    proof = capture["structuredContent"]
    x, y = proof["image"]["width"] // 3, proof["image"]["height"] // 3
    client.ok("pointer_move", {"capture_id": proof["capture_id"], "display": primary["display"],
                               "x": x, "y": y})
    region, image = proof["region"], proof["image"]
    expected = (region["left"] + (2 * x + 1) * region["width"] // (2 * image["width"]),
                region["top"] + (2 * y + 1) * region["height"] // (2 * image["height"]))
    position = client.ok("cursor_position")["structuredContent"]
    require((position["x"], position["y"]) == expected,
            f"pointer landed at {position['x']},{position['y']}, expected {expected}")
    client.error("pointer_move", {"capture_id": proof["capture_id"],
                                  "display": primary["display"], "x": x, "y": y},
                 "invalid_argument")


def run(executable, pointer=False):
    reference = json.loads(REFERENCE.read_text(encoding="utf-8"))
    client = Client(executable)
    try:
        tools = client.request("tools/list")["tools"]
        require(tools[:27] == reference, "tools/list must start with the 27 rsautogui definitions")
        require([tool["name"] for tool in tools[27:]] == ["screen_size", *CUA_TOOLS],
                "screen_size then the cua extensions follow the rsautogui tools")

        status = client.ok("session_status")["structuredContent"]
        require(isinstance(status["ready"], bool), "session_status reports readiness")
        require(status["has_capture_proof"] is False, "no proof before any capture")

        position = client.ok("cursor_position")["structuredContent"]
        require("windows desktop physical pixels" in position["coordinates"],
                "cursor_position names its coordinate space")

        displays = client.ok("displays_list")["structuredContent"]["displays"]
        require(displays and sum(1 for d in displays if d["primary"]) == 1,
                "exactly one primary display")
        primary = next(d for d in displays if d["primary"])
        require(primary["display"].startswith("d1-"), "display references carry their generation")

        shot = client.ok("display_capture", {"display": primary["display"], "max_width": 256})
        capture = shot["structuredContent"]
        width, height = png_size(shot)
        require(width == min(256, primary["rect"]["width"]), "max_width limits the PNG width")
        require((capture["image"]["width"], capture["image"]["height"]) == (width, height),
                "reported image size matches the PNG")
        require(capture["capture_id"] == "c1", "capture ids count from c1")
        require(client.ok("session_status")["structuredContent"]["has_capture_proof"] is True,
                "readiness queries keep the proof")

        # A pointer call that names the wrong owner is refused before any input
        # and uses up the proof.
        client.error("pointer_move", {"capture_id": capture["capture_id"], "x": 1, "y": 1,
                                      "target": "w0-0"}, "invalid_argument")
        require(client.ok("session_status")["structuredContent"]["has_capture_proof"] is False,
                "a refused pointer call consumes the proof")

        # Listing displays again retires earlier references.
        client.ok("displays_list")
        client.error("display_capture", {"display": primary["display"]}, "invalid_argument")

        windows = client.ok("windows_list")["structuredContent"]["windows"]
        require(all(w["target"].startswith("w1-") for w in windows), "window targets are scoped")
        if windows:
            tree = client.ok("ui_snapshot", {"target": windows[0]["target"], "max_nodes": 20})
            require(tree["structuredContent"]["nodes"], "ui_snapshot returns nodes")
        require(client.ok("window_wait", {"state": "absent", "timeout": 0,
                                          "title": "no window has this title 7f3a"})
                ["structuredContent"] is not None, "window_wait answers for an absent window")

        # Argument errors use the rsautogui error contract and reach no backend.
        missing = client.error("windows_list", {"nope": 1}, "invalid_argument")
        require({"code", "message", "hint", "retryable"} <= set(missing), "structured error fields")
        client.error("type_text", {"target": "w0-0", "text": "x"}, "invalid_argument")
        client.error("hotkey", {"target": "w0-0", "keys": ["ctrl", "alt", "f12"]},
                     "invalid_argument")
        client.error("paste_text", {"target": "w0-0", "text": "a\u0000b"}, "invalid_argument")
        client.error("drag_path", {"capture_id": "c9", "display": "d0-0",
                                   "points": [{"x": 1, "y": 1}]}, "invalid_argument")
        client.error("run", {"steps": [{"tool": "run", "arguments": {"steps": []}}]},
                     "invalid_argument")

        batch = client.ok("run", {"settle_ms": 0, "steps": [
            {"tool": "displays_list"}, {"tool": "cursor_position", "arguments": {}}]})
        summary = batch["structuredContent"]
        require(summary["completed"] == 2 and summary["stopped_at"] is None,
                "run completes both read-only steps")

        saver = client.ok("screensaver", {"action": "status"})
        require(saver["structuredContent"] is not None, "screensaver status is read-only")

        # cppautogui 0.3.2 calls keep working next to the rsautogui forms.
        size = client.ok("screen_size")["structuredContent"]
        require(size["width"] > 0 and size["height"] > 0, "screen_size extension")
        legacy = client.ok("capture", {"max_width": 256})
        require(png_size(legacy)[0] <= 256, "primary-monitor capture without a target")
        require(client.ok("session_status")["structuredContent"]["has_capture_proof"] is True,
                "the legacy capture issues the proof")
        client.ok("displays_list")
        require(client.ok("session_status")["structuredContent"]["has_capture_proof"] is False,
                "a listing clears the legacy proof as well")
        client.ok("capture", {"max_width": 256})
        client.ok("run", {"steps": [{"tool": "displays_list", "arguments": {}}]})
        require(client.ok("session_status")["structuredContent"]["has_capture_proof"] is False,
                "a structured run step also clears a legacy proof")
        old_run = client.ok("run", {"steps": [{"tool": "screen_size"}, {"tool": "session_status"}]})
        require(len(old_run["structuredContent"]["results"]) == 2, "flattened run steps")
        if pointer:
            check_pointer(client)
    finally:
        client.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    parser.add_argument("--pointer", action="store_true",
                        help="also move the real pointer through a display capture proof")
    options = parser.parse_args()
    require(sys.platform == "win32", "A usable Windows desktop session is required")
    run(options.executable.resolve(strict=True), options.pointer)
    print("parity MCP smoke: ok")
