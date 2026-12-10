"""Black-box probes of native/main.cpp framing, JSON nesting and id handling.

Runs the built cppautogui-control.exe in `mcp` mode. Only `ping` and invalid
input are sent, so no desktop session is created and no input is injected.

usage: python mcp_framing.py path/to/cppautogui-control.exe
"""
import json
import subprocess
import sys

K_MAX = 1024 * 1024  # include/autogui/mcp_server.hpp kMaxMessageBytes
EXE = sys.argv[1]
PING = '{"jsonrpc":"2.0","id":1,"method":"ping"}'


def run(payload: bytes):
    p = subprocess.run([EXE, "mcp"], input=payload, capture_output=True, timeout=60)
    out = [json.loads(x) for x in p.stdout.decode().splitlines() if x.strip()]
    return p.returncode, out


def padded(total, newline):
    line = PING + " " * (total - len(PING))
    assert len(line) == total
    return line.encode() + (b"\n" if newline else b"")


print("== framing: payload length L (bytes before the newline) ==")
for newline in (True, False):
    for delta in (-1, 0, 1, 2, 3):
        rc, out = run(padded(K_MAX + delta, newline))
        verdict = ("accepted" if out and "result" in out[0]
                   else out[0]["error"]["message"] if out else "no output")
        print(f"L=kMax{delta:+d} newline={newline!s:5} rc={rc} -> {verdict}")

print("== nesting: a field holding N nested arrays inside the request object ==")
for n in (62, 63, 64, 65, 66):
    body = '{"jsonrpc":"2.0","id":1,"method":"ping","x":' + "[" * n + "]" * n + "}"
    rc, out = run((body + "\n").encode())
    print(f"arrays={n} (levels incl. top object = {n + 1}) -> "
          f"{'accepted' if 'result' in out[0] else out[0]['error']['message']}")

print("== id handling ==")
for ident in ('1', '"a"', 'null', '1.5', 'true', '[1]', '18446744073709551615', '-1'):
    body = '{"jsonrpc":"2.0","id":%s,"method":"ping"}\n' % ident
    rc, out = run(body.encode())
    print(f"id={ident:22} -> {json.dumps(out[0]) if out else 'no reply'}")
