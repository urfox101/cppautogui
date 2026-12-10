"""Does an attempt with a wrong capture_id consume the capture proof?

Legacy route (visual_session.cpp pointer()): a wrong id throws before anything
invalidates the proof, so the live proof survives the failed attempt.
Parity route (parity/pointer_tools.cpp call_pointer()): the proof is moved out
of the session and reset before the id is compared, so the same attempt burns it.

Neither probe injects input: both failing attempts are rejected on the id check
before the cursor is touched. Only read-only captures (primary monitor image,
displays_list/display_capture) are taken. `session_status.has_capture_proof`
(`proof_ready() || parity_proof_ready()`) reports the state.

usage: python proof_wrong_id.py path/to/cppautogui-control.exe
"""
import json
import os
import subprocess
import sys
import tempfile

EXE = sys.argv[1]


class Server:
    def __init__(self, local):
        env = dict(os.environ, LOCALAPPDATA=local, AUTOGUI_OVERLAY="0", AUTOGUI_ACTION_LOG="0")
        self.p = subprocess.Popen([EXE, "mcp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
        self.n = 0
        self.rpc("initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                                "clientInfo": {"name": "probe", "version": "0"}})
        self.p.stdin.write(b'{"jsonrpc":"2.0","method":"notifications/initialized"}\n')
        self.p.stdin.flush()

    def rpc(self, method, params):
        self.n += 1
        self.p.stdin.write((json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method,
                                        "params": params}) + "\n").encode())
        self.p.stdin.flush()
        return json.loads(self.p.stdout.readline())

    def tool(self, name, arguments=None):
        r = self.rpc("tools/call", {"name": name, "arguments": arguments or {}})["result"]
        return r["structuredContent"], r["isError"]

    def has_proof(self):
        return self.tool("session_status")[0]["has_capture_proof"]

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=30)


with tempfile.TemporaryDirectory() as local:
    s = Server(local)
    data, err = s.tool("capture", {"max_width": 256})
    print("legacy capture            : isError =", err, "capture_id =", data["capture_id"])
    print("  has_capture_proof       :", s.has_proof())
    data2, err2 = s.tool("click_at", {"capture_id": "not-the-id", "x": 0, "y": 0})
    print("legacy click_at wrong id  : isError =", err2, "|", data2.get("code"))
    print("  has_capture_proof after :", s.has_proof(), "   <- proof survived a failed attempt")

    displays = s.tool("displays_list")[0]["displays"]
    key = displays[0]["display"]
    data, err = s.tool("display_capture", {"display": key, "region": {"left": displays[0]["rect"]["left"],
                       "top": displays[0]["rect"]["top"], "width": 64, "height": 64}})
    print("parity display_capture    : isError =", err, "capture_id =", data["capture_id"])
    print("  has_capture_proof       :", s.has_proof())
    data2, err2 = s.tool("click_at", {"display": key, "capture_id": "not-the-id", "x": 0, "y": 0})
    print("parity click_at wrong id  : isError =", err2, "|", data2.get("code"))
    print("  has_capture_proof after :", s.has_proof(), "   <- proof burned")
    s.close()
