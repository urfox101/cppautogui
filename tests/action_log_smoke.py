"""Exercise MCP action logs with synthetic arguments and an isolated LOCALAPPDATA."""

import json
import os
from pathlib import Path
import sys
import tempfile
from unittest.mock import patch

from visual_mcp_smoke import Client, require, stop


def entries(root):
    return [json.loads(line) for path in root.glob("actions-*.jsonl")
            for line in path.read_text(encoding="utf-8").splitlines()]


def initialize(executable, temporary, **settings):
    with patch.dict(os.environ, {"AUTOGUI_ALLOW_LAUNCH": "0", "AUTOGUI_OVERLAY": "0"} | settings):
        client = Client(executable, temporary)
    try:
        client.send("initialize")
        client.send("notifications/initialized", notification=True)
        return client
    except BaseException:
        stop(client.process)
        raise


def close(client):
    try:
        client.process.stdin.close()
        require(client.process.wait(timeout=5) == 0, "MCP server did not exit cleanly")
    finally:
        stop(client.process)
        client.process.stdout.close()


def run(executable):
    with tempfile.TemporaryDirectory(prefix="cppautogui-action-log-") as temporary:
        data = Path(temporary) / "AutoGui"
        data.mkdir()
        settings = data / "settings.json"
        logs = data / "logs"
        settings.write_text('{"action_log": false}', encoding="utf-8-sig")
        with patch.dict(os.environ, {"AUTOGUI_ACTION_LOG": ""}):
            client = initialize(executable, temporary)
        try:
            client.call("cursor_position")
            require(not entries(logs), "BOM settings must disable action logging")
            settings.write_text('{"action_log": true}', encoding="utf-8")
            client.call("cursor_position")
            require(len(entries(logs)) == 1, "combined status routes must log only once")
            client.call("click_at", {"capture_id": "unused", "x": 18, "y": 34}, expect_error=True)

            secret = "REDACTION_測試✨"
            redacted = f"[{len(secret)} chars]"
            client.call("type_text", {"text": secret, "bad_field": secret}, expect_error=True)
            for name in ("type_text", "paste_text", "ui_set_value"):
                client.call(name, {"target": "w0-0", "text": secret}, expect_error=True)
            client.call("app_launch", {"path": "C:/fixture.exe", "args": [secret]},
                        expect_error=True)
            client.call("click_at", {"capture_id": {"secret_key": secret},
                                      "x": 0, "y": 0}, expect_error=True)

            step = {"tool": "type_text", "arguments": {"target": "w0-0", "text": secret}}
            batch = client.call("run", {"steps": [{"tool": "cursor_position"}, step]})
            require(batch["structuredContent"]["stopped_at"] == 1, "expected stale-target error")
            require(not any(secret in path.read_text(encoding="utf-8") or
                            "secret_key" in path.read_text(encoding="utf-8")
                            for path in logs.glob("actions-*.jsonl")),
                    "raw text or nested keys leaked to the log")
            rows = entries(logs)
            require(len(rows) == 11, f"expected one log per executed tool, got {len(rows)}")
            require(rows[1]["args"] == {"capture_id": "unused", "x": 18, "y": 34},
                    "legacy coordinates were not logged")
            require(rows[2]["args"] == {"text": redacted}, "legacy text was not redacted")
            for row in rows[3:6]:
                require(row["args"] == {"target": "w0-0", "text": redacted} and not row["ok"],
                        "parity tool arguments were not redacted")
            require(rows[6]["args"]["args"] == "[1 args]", "process arguments were not hidden")
            require(rows[8]["in_run"] and rows[9]["in_run"], "batch steps were not marked")
            require(rows[9]["args"] == {"target": "w0-0", "text": redacted},
                    "batch step lost its sanitized args")
            require(rows[10]["args"]["steps"][1]["arguments"]["text"] == redacted,
                    "parent batch contained unsanitized args")
        finally:
            close(client)

        client = initialize(executable, temporary, AUTOGUI_ACTION_LOG=" OFF ")
        try:
            client.call("cursor_position")
            require(len(entries(logs)) == 11, "process option must override enabled settings")
        finally:
            close(client)
    print("action-log settings, legacy/parity arguments and nested redaction: ok")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve(strict=True))
