#!/usr/bin/env python3
"""Static contracts for the companion app's button callback wiring.

The baseline demo's deep-sleep key-wake guard lived in main.c and was covered by
this contract. The companion application (feature/child-companion-chat) replaced
main.c and never enters deep sleep in M1, so the wake guard is gone; the
button-callback contract that still matters is: the callback runs on the shared
esp_timer task and must only enqueue events — never block, never touch LVGL or
audio, and never filter event types (dropping a RELEASE would stick the
push-to-talk session in LISTENING).
"""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]


def read(relative_path: str) -> str:
    return (ROOT / relative_path).read_text(encoding="utf-8")


def function_body(source: str, name: str) -> str:
    match = re.search(rf"\b{re.escape(name)}\s*\([^;]*?\)\s*\{{", source)
    if not match:
        raise AssertionError(f"function not found: {name}")
    start = match.end() - 1
    depth = 0
    for index in range(start, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start + 1:index]
    raise AssertionError(f"function is unterminated: {name}")


class CompanionButtonWiringTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.companion = read("main/companion.c")
        cls.main = read("main/main.c")

    def test_button_callback_only_enqueues(self) -> None:
        # on_button runs on the shared esp_timer task: enqueue and return.
        body = function_body(self.companion, "on_button")
        self.assertIn("post_event(", body)
        self.assertIn("xQueueSend(", function_body(self.companion, "post_event"))
        for forbidden in ("bsp_lvgl_", "bsp_audio_", "esp_websocket_", "lv_"):
            self.assertNotIn(forbidden, body)

    def test_button_callback_drops_no_event_type(self) -> None:
        # PTT semantics rely on RELEASE always reaching the main loop; the
        # callback must not early-return on specific event types.
        body = function_body(self.companion, "on_button")
        self.assertNotIn("BSP_BTN_", body)

    def test_main_enters_companion_app(self) -> None:
        self.assertIn("companion_app_start(", self.main)


if __name__ == "__main__":
    unittest.main()
