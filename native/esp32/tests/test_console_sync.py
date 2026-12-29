"""Synthetic serial synchronization; no hardware or secret input."""
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0,str(Path(__file__).parents[1]))
import console_sync


class ControlLines(unittest.TestCase):
    def test_native_usb_on_mac_keeps_initial_control_lines(self):
        port = Port(None)
        with patch.object(console_sync.sys, "platform", "darwin"):
            console_sync.configure_console(port, "test")
        self.assertEqual(port.port, "test")
        self.assertFalse(hasattr(port, "dtr") or hasattr(port, "rts"))
        self.assertFalse(port.writes)


class Port:
    def __init__(self, respond_to):
        self.respond_to = respond_to
        self.writes = []
        self.output = bytearray(b"stale lighthome> ")

    def reset_input_buffer(self):
        self.output.clear()

    def write(self, data):
        self.writes.append(data)
        if data == self.respond_to:
            self.output.extend(b"\r\nlighthome> ")

    def flush(self):
        pass

    def read(self, n):
        data = bytes(self.output[:n])
        del self.output[:n]
        return data


class ConsoleSync(unittest.TestCase):
    def run_sync(self, port, confirmed=False):
        ticks = iter(i / 10 for i in range(1000))
        with patch.object(console_sync.time, "monotonic", side_effect=lambda: next(ticks)):
            console_sync.synchronize_console(port, confirmed)

    def test_cancel_before_any_submission(self):
        port = Port(b"\x03")
        self.run_sync(port)
        self.assertEqual(port.writes, [b"\x03"])

    def test_stale_prompt_does_not_authorize_enter(self):
        port = Port(None)
        with self.assertRaises(TimeoutError):
            self.run_sync(port)
        self.assertEqual(port.writes, [b"\x03"])

    def test_only_confirmed_idle_console_allows_enter_fallback(self):
        port = Port(b"\r")
        self.run_sync(port, True)
        self.assertEqual(port.writes, [b"\x03", b"\r"])
        port = Port(b"\x03")
        self.run_sync(port, True)
        self.assertEqual(port.writes, [b"\x03"])


if __name__ == "__main__":
    unittest.main()
