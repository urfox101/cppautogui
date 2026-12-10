"""Checks the rsautogui tool catalogue snapshots used by the native parity code.

Run with: python native\\parity\\tests\\test_parity_catalog.py
"""

import json
import os
import pathlib
import re
import unittest

PARITY_DIR = pathlib.Path(__file__).resolve().parent.parent
REFERENCE_PATH = PARITY_DIR / "rsautogui_tools.json"
HEADER_TEMPLATE = PARITY_DIR / "tools_data.hpp.in"

REFERENCE_NAMES = [
    "session_status", "displays_list", "display_capture", "window_to_display",
    "windows_list", "window_control", "capture", "locate", "click_image",
    "click_at", "pointer_move", "drag", "scroll", "cursor_position",
    "window_wait", "app_launch", "type_text", "hotkey", "screensaver",
    "ui_snapshot", "ui_click", "ui_set_value", "ui_wait", "wait_change",
    "drag_path", "paste_text", "run",
]

RAW_LITERAL = re.compile(r'R"toolcatalog\((.*?)\)toolcatalog"', re.DOTALL)


def load_json(path):
    with path.open(encoding="utf-8") as handle:
        return json.load(handle)


def header_json_text():
    configured = os.environ.get("CPP_AUTOGUI_PARITY_CATALOG_HEADER")
    if configured:
        text = pathlib.Path(configured).read_text(encoding="utf-8")
    else:
        # Also support running the snapshot tests without a CMake build tree.
        text = HEADER_TEMPLATE.read_text(encoding="utf-8").replace(
            "@PARITY_TOOL_DEFINITIONS@", REFERENCE_PATH.read_text(encoding="utf-8")
        )
    literals = RAW_LITERAL.findall(text)
    if not literals:
        raise AssertionError("no toolcatalog raw string literal in tools_data.hpp")
    return "".join(literals)


class ParityCatalogTest(unittest.TestCase):
    def setUp(self):
        self.reference = load_json(REFERENCE_PATH)

    def test_reference_has_27_unique_named_tools_in_rsautogui_order(self):
        names = [tool["name"] for tool in self.reference]
        self.assertEqual(len(self.reference), 27)
        self.assertEqual(len(set(names)), 27)
        self.assertEqual(names, REFERENCE_NAMES)

    def test_every_definition_has_required_shape(self):
        for tool in self.reference:
            name = tool.get("name")
            with self.subTest(tool=name):
                self.assertIsInstance(tool.get("title"), str)
                self.assertTrue(tool["title"])
                self.assertIsInstance(tool.get("description"), str)
                self.assertTrue(tool["description"])
                self.assertEqual(tool["inputSchema"]["type"], "object")
                self.assertEqual(tool["outputSchema"]["type"], "object")
                self.assertIsInstance(tool["annotations"]["readOnlyHint"], bool)

    def test_header_literal_parses_to_reference(self):
        header_value = json.loads(header_json_text())
        self.assertEqual(header_value, self.reference)


if __name__ == "__main__":
    unittest.main()
