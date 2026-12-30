"""Synthetic console replies only. No serial hardware or credentials."""
import contextlib
import importlib.util
import io
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).parents[1]
sys.path.insert(0, str(ROOT))
SPEC = importlib.util.spec_from_file_location("radio_log", ROOT / "radio-log.py")
log = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(log)

EVENT = b"radio_event seq=1 ms=123 event=disconnected a=201 b=-72"
WIFI = (b"wifi_started=1 ipv6_linklocal=0 ipv6_global=0 interface=1 associated=0 disconnect_reason=201 "
        b"thread_routes=0 channel=0 rssi=-70 driver_running=1 recovery_phase=1 connect_attempts=1 "
        b"driver_restarts=0 recovery_errors=0 band_policy=0 active_band=0 connect_error=0 "
        b"timeouts=0 router_refreshes=0")


class Port:
    def __init__(self):
        self.writes = []
        self.pending = b""

    def write(self, data):
        self.writes.append(data)
        reply = {b"radio-log\r": EVENT, b"wifi-status\r": WIFI}.get(data, b"")
        self.pending = b"ignore this\r\n" + reply + b"\r\n" + log.PROMPT

    @property
    def in_waiting(self):
        return min(7, len(self.pending))

    def read(self, size):
        data, self.pending = self.pending[:size], self.pending[size:]
        return data


class RadioLogTest(unittest.TestCase):
    def test_passive_subscription_excludes_addresses_and_unrelated_output(self):
        status = b"passive_wheel_live=1 passive_events=3"
        lines = [status, status + b" peer=other", b"passive_wheel_live=2 passive_events=3"]
        self.assertEqual(list(log.Filter().records(b"matter-status", lines)), [status.decode()])
        self.assertEqual(list(log.Filter().records(b"wifi-status", lines)), [])

    def test_passive_positions_allow_only_bounded_step_and_press_counters(self):
        rows = [b"passive_position=1 up=0 down=0 press=0",
                b"passive_position=2 up=25 down=1 press=3",
                b"passive_position=3 up=4294967295 down=20 press=1"]
        invalid = [rows[0] + b" peer=other", rows[0].replace(b"=1", b"=4"),
                   rows[0].replace(b"=1", b"=0"), rows[1].replace(b"25", b"-1"),
                   rows[2].replace(b"20", b"12345678901"), rows[0].replace(b" press=0", b"")]
        self.assertEqual(list(log.Filter().records(b"matter-status", rows + invalid)),
                         [row.decode() for row in rows])
        self.assertEqual(list(log.Filter().records(b"radio-log", rows)), [])

    def test_zigbee_cycle_summary_excludes_extra_fields(self):
        row = b"radio_event seq=1 ms=100 event=zb_cycles a=2 b=33685761"
        self.assertEqual(list(log.Filter().records(b"radio-log", [row + b" peer=other", row])),
                         [row.decode()])

    def test_busy_delay_only_accepts_numeric_fields(self):
        row = b"radio_event seq=1 ms=55 event=case_wait a=5000 b=5178"
        self.assertEqual(list(log.Filter().records(b"radio-log", [row + b" extra", row])),
                         [row.decode()])

    def test_wheel_connection_stages(self):
        rows = [f"radio_event seq={i} ms=50 event=wheel_{stage} a=-16 b=100".encode()
                for i, stage in enumerate(("discovery", "case_start", "case_result", "subscribe"), 1)]
        self.assertEqual(list(log.Filter().records(b"radio-log",rows+[rows[-1]+b" peer=other"])),
                         [row.decode() for row in rows])

    def test_close_session_counts_only(self):
        row = b"radio_event seq=1 ms=1000 event=case_close a=1 b=2"
        self.assertEqual(list(log.Filter().records(b"radio-log", [row, row+b" peer=other"])),
                         [row.decode()])

    def test_temporary_wheel_trial(self):
        row = b"wheel_trial_position=3 remaining_ms=75000"
        self.assertEqual(list(log.Filter().records(b"matter-status",[row,row+b" peer=other"])),[row.decode()])
        messages = [b"radio_event seq=1 ms=100 event=wheel_command a=1 b=50",
                    b"radio_event seq=2 ms=200 event=wheel_readback a=-1 b=150"]
        self.assertEqual(list(log.Filter().records(b"radio-log",messages)),[m.decode() for m in messages])

    def test_auto_color_records(self):
        rows = [b"radio_event seq=1 ms=50 event=auto_sample a=128 b=2",
                b"radio_event seq=2 ms=50 event=auto_value a=340 b=0",
                b"radio_event seq=3 ms=600 event=auto_color a=-1 b=550",
                b"radio_event seq=4 ms=610 event=level_probe a=1 b=55"]
        self.assertEqual(list(log.Filter().records(b"radio-log",rows)),[row.decode() for row in rows])

    def test_peer_route_no_address(self):
        row = b"radio_event seq=1 ms=123 event=peer_route a=-1 b=2500"
        self.assertEqual(list(log.Filter().records(b"radio-log", [row+b" ip=fd00::1", row])), [row.decode()])

    def test_missing_and_discovery(self):
        rows = [b"radio_event seq=3 ms=10 event=ip6_request a=0 b=1",
                b"radio_event seq=4 ms=20010 event=ip6_recover a=0 b=20000",
                b"radio_event seq=6 ms=26000 event=discovery a=0 b=2500"]
        self.assertEqual(list(log.Filter().records(b"radio-log", rows)),
                         ["radio_gap missing=2 next_seq=3", rows[0].decode(), rows[1].decode(),
                          "radio_gap missing=1 next_seq=6", rows[2].decode()])

    def test_concurrent_bridge_records(self):
        rows = [b"radio_event seq=1 ms=10 event=bridge_start a=0 b=0",
                b"radio_event seq=2 ms=2345 event=bridge_sample a=1 b=2335",
                b"radio_event seq=3 ms=3456 event=bridge_result a=-8 b=3446"]
        self.assertEqual(list(log.Filter().records(b"radio-log", rows + [rows[-1]+b" peer=example"])),
                         [row.decode() for row in rows])

    def test_coordinator_resume_and_failure(self):
        events = [b"radio_event seq=1 ms=1800 event=zb_resume a=0 b=0",
                  b"radio_event seq=2 ms=2100 event=zb_failure a=9 b=1"]
        records = log.Filter().records(b"radio-log", events + [
            b"radio_event seq=3 ms=2110 event=zb_failure a=9 b=1 device=example"])
        self.assertEqual(list(records), [event.decode() for event in events])

    def test_strict_filter_by_command(self):
        trace = log.Filter()
        invalid = [b"ssid=example", b"address=fd00::1", b"peer=123", EVENT + b" ssid=example",
                   EVENT.replace(b"disconnected", b"unknown"), b"\xff" + EVENT, WIFI + b" other=1"]
        self.assertEqual(list(trace.records(b"radio-log", invalid + [WIFI, EVENT])), [EVENT.decode()])
        self.assertEqual(list(trace.records(b"wifi-status", invalid + [EVENT, WIFI])), [WIFI.decode()])
        self.assertEqual(list(trace.records(b"matter-status", [b"Matter route running=1 stop_requested=0 result=-10",
                                                               b"mDNS socket_joined=1 last_error=0 managed_stack_remaining=32000"])),
                         ["Matter route running=1 stop_requested=0 result=-10",
                          "mDNS socket_joined=1 last_error=0 managed_stack_remaining=32000"])

    def test_deduplicate_and_restart(self):
        trace = log.Filter()
        for uptime, expected in [(8000, 1), (9100, 0), (500, 1)]:
            list(trace.records(b"radio-sample", [f"reset_reason=3 uptime_ms={uptime}".encode()]))
            self.assertEqual(len(list(trace.records(b"radio-log", [EVENT, EVENT]))), expected)
        self.assertEqual(trace.boot, 1)

    def test_new_boot_after_long_sampling_pause(self):
        trace = log.Filter()
        for token, uptime in [(1, 2000), (2, 3000)]:
            list(trace.records(b"radio-sample", [f"radio_boot={token}".encode(),
                 f"reset_reason=3 uptime_ms={uptime}".encode()]))
            self.assertEqual(len(list(trace.records(b"radio-log", [EVENT]))), 1)
        self.assertEqual(trace.boot, 1)

    def test_read_only_and_relative_time(self):
        port = Port()
        output = io.StringIO()
        with contextlib.redirect_stdout(output), patch.object(log.time, "sleep"):
            log.collect(port, 2, 1)
        self.assertEqual(port.writes, [b"radio-sample\r", b"wifi-status\r", b"zigbee-status\r", b"matter-status\r",
                                       b"radio-log\r"] * 2)
        self.assertEqual(output.getvalue().count("radio_event"), 1)
        self.assertEqual(output.getvalue().count("wifi_started"), 2)
        self.assertNotIn("ignore", output.getvalue())
        self.assertRegex(output.getvalue(), r"^t=\d+\.\d{3} boot=0 ")
        with self.assertRaises(ValueError):
            log.request(port, b"restart")
        self.assertEqual(len(port.writes), 10)

    def test_oversized_reply_aborts(self):
        with patch.object(log, "MAX_REPLY", 12), self.assertRaises(TimeoutError):
            log.request(Port(), b"radio-log")
