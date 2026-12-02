"""Exercise binary SDK version reporting and non-mutating MCP discovery."""

import json
from pathlib import Path
import subprocess
import sys


def main() -> None:
    executable = str(Path(sys.argv[1]).resolve(strict=True))
    expected_version = sys.argv[2] if len(sys.argv) > 2 else "0.3.2"
    version = subprocess.run(
        [executable, "--version"], capture_output=True, text=True, timeout=10, check=True
    )
    if version.stdout.strip() != f"cppautogui-control {expected_version}":
        raise RuntimeError(f"Unexpected version: {version.stdout!r}")

    messages = [
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {
                "protocolVersion": "2025-11-25",
                "capabilities": {},
                "clientInfo": {"name": "sdk-smoke", "version": "1"},
            },
        },
        {"jsonrpc": "2.0", "method": "notifications/initialized"},
        {"jsonrpc": "2.0", "id": 2, "method": "tools/list"},
    ]
    mcp = subprocess.run(
        [executable, "mcp"],
        input="".join(json.dumps(message) + "\n" for message in messages),
        capture_output=True,
        text=True,
        timeout=10,
        check=True,
    )
    responses = [json.loads(line) for line in mcp.stdout.splitlines()]
    if [response.get("id") for response in responses] != [1, 2]:
        raise RuntimeError(f"Unexpected MCP responses: {responses!r}")
    init = responses[0]["result"]
    if init["protocolVersion"] != "2025-11-25" or init["serverInfo"] != {
        "name": "cppautogui-control",
        "version": expected_version,
    }:
        raise RuntimeError(f"Unexpected MCP initialization: {init!r}")
    tools = {tool["name"] for tool in responses[1]["result"]["tools"]}
    expected = {"session_status", "cursor_position", "screen_size"}
    if missing := expected - tools:
        raise RuntimeError(f"Missing MCP tools: {sorted(missing)}")
    print("CLI version and MCP discovery passed")


if __name__ == "__main__":
    main()
