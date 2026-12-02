"""Exercise the native MCP framing boundary without any interactive desktop input."""

import json
from pathlib import Path
import subprocess
import sys


def exchange(exe, messages):
    run = subprocess.run([exe, "mcp"], input=b"\n".join(messages) + b"\n",
                         stdout=subprocess.PIPE, timeout=10)
    return run.returncode, [json.loads(line) for line in run.stdout.splitlines()]


def main():
    exe = Path(sys.argv[1]).resolve(strict=True)
    ping = b'{"jsonrpc":"2.0","id":"ping","method":"ping"}'
    limit = 1 << 20
    for size in (limit - 1, limit, limit + 1, limit + 2):
        code, replies = exchange(exe, [ping.ljust(size)])
        assert len(replies) == 1
        if size <= limit:
            assert code == 0 and replies[0] == {"jsonrpc": "2.0", "id": "ping", "result": {}}
        else:
            assert code != 0 and replies[0]["error"]["code"] == -32600

    code, replies = exchange(exe, [
        b'{"jsonrpc":"2.0","id":1,"method":"tools/list"}',
        b'{"jsonrpc":"2.0","method":"notifications/initialized"}',
        b'{"jsonrpc":"2.0","id":2,"method":"tools/list"}',
        b'[' * 128 + b'0' + b']' * 128,
        ping,
    ])
    assert code == 0
    assert [r["error"]["code"] for r in replies[:-1]] == [-32002, -32002, -32700]
    assert replies[-1]["result"] == {}
    print("MCP request limits, initialization gate and recovery passed")


if __name__ == "__main__":
    main()
