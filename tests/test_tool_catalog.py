"""Verify the native MCP catalog preserves the original tools' public inputs."""

import json
from pathlib import Path
import unittest


CATALOG_PATH = Path(__file__).resolve().parents[1] / "native" / "tools.json"


class ToolCatalogTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.catalog = json.loads(CATALOG_PATH.read_text(encoding="utf-8"))
        cls.schemas = {tool["name"]: tool["inputSchema"] for tool in cls.catalog}

    def test_legacy_tool_names_and_required_arguments(self):
        expected = {
            "session_status": [],
            "cursor_position": [],
            "screen_size": [],
            "capture": [],
            "click_at": ["capture_id", "x", "y"],
            "pointer_move": ["capture_id", "x", "y"],
            "drag": ["capture_id", "x1", "y1", "x2", "y2"],
            "scroll": ["capture_id"],
            "type_text": ["text"],
            "hotkey": ["keys"],
            "wait_change": [],
            "screensaver": [],
            "run": ["steps"],
        }
        self.assertEqual([tool["name"] for tool in self.catalog], list(expected))
        for tool in self.catalog:
            with self.subTest(tool=tool["name"]):
                schema = tool["inputSchema"]
                self.assertTrue(tool["description"].strip())
                self.assertEqual(schema["type"], "object")
                self.assertIs(schema["additionalProperties"], False)
                self.assertEqual(schema.get("required", []), expected[tool["name"]])
                self.assertLessEqual(set(schema.get("required", [])), schema["properties"].keys())

    def test_capture_only_advertises_supported_primary_monitor_input(self):
        properties = self.schemas["capture"]["properties"]
        self.assertEqual(set(properties), {"max_width"})
        width = properties["max_width"]
        self.assertEqual((width["type"], width["minimum"], width["maximum"]), ("integer", 256, 16384))

    def test_defaults_and_step_shape(self):
        scroll = self.schemas["scroll"]["properties"]
        self.assertEqual((scroll["dy"]["default"], scroll["dx"]["default"]), (0, 0))
        self.assertEqual(self.schemas["screensaver"]["properties"]["action"]["default"], "status")
        timeout = self.schemas["wait_change"]["properties"]["timeout_ms"]
        self.assertEqual((timeout["minimum"], timeout["default"], timeout["maximum"]), (0, 50, 5000))
        steps = self.schemas["run"]["properties"]["steps"]
        self.assertEqual((steps["minItems"], steps["maxItems"]), (1, 8))
        self.assertEqual(steps["items"]["required"], ["tool"])
        self.assertTrue(steps["items"]["additionalProperties"])
        self.assertEqual(steps["items"]["properties"]["tool"]["enum"], list(self.schemas))


if __name__ == "__main__":
    unittest.main()
