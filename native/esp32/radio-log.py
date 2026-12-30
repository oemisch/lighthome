#!/usr/bin/env python3
"""Read bounded, filtered LightHome USB diagnostics. Redirect stdout to a private log."""
import argparse
import re
import sys
import time

from console_sync import configure_console, PROMPT, synchronize_console


def fields(names):
    return re.compile(b" ".join(name + rb"=-?[0-9]{1,19}" for name in names.split()))


STATUS = {
    b"wifi-status": (
        fields(b"wifi_started ipv6_linklocal ipv6_global interface associated disconnect_reason "
               b"thread_routes channel rssi driver_running recovery_phase connect_attempts "
               b"driver_restarts recovery_errors band_policy active_band connect_error timeouts router_refreshes"),
        re.compile(rb"wifi_status_busy=1"),
    ),
    b"zigbee-status": (
        fields(b"zigbee_started stack_running network_ready resume_only startup_failure channel"),
    ),
    b"matter-status": (
        re.compile(rb"Matter route running=[01] stop_requested=[01] result=-?[0-9]{1,10}"),
        re.compile(rb"Managed fresh lamp mask=0x[0-9a-f]{4} subscribed wheel mask=0x[0-9a-f]{2}"),
        re.compile(rb"passive_wheel_live=[01] passive_events=[0-9]{1,10}"),
        re.compile(rb"wheel_trial_position=[0-3] remaining_ms=[0-9]{1,5}"),
        re.compile(rb"passive_position=[1-3] up=[0-9]{1,10} down=[0-9]{1,10} press=[0-9]{1,10}"),
        re.compile(rb"mDNS socket_joined=[01] last_error=-?[0-9]{1,10} managed_stack_remaining=[0-9]{1,10}"),
    ),
    b"radio-sample": (
        fields(b"radio_sample_us idle_us"),
        re.compile(rb"radio_boot=[0-9]{1,10}"),
        fields(b"reset_reason uptime_ms"),
        fields(b"internal_free internal_largest psram_total psram_free internal_min_free psram_min_free"),
    ),
}
EVENT = re.compile(
    rb"radio_event seq=([0-9]{1,10}) ms=([0-9]{1,19}) event="
    rb"(?:sta_start|sta_stop|associated|disconnected|beacon_timeout|channel|scan|connect|cancel|"
    rb"driver_stop|driver_start|link_local|global_ip|routes|router_refresh|lab_drop|zigbee_ready|"
    rb"case_start|case_result|lamp_read|transport|authmode|heap|scan_hint|zb_resume|zb_failure|bridge_start|bridge_sample|bridge_result|discovery|ip6_request|ip6_recover|peer_route|auto_color|auto_sample|auto_value|level_probe|wheel_discovery|wheel_case_start|wheel_case_result|wheel_subscribe|case_close|wheel_command|wheel_readback|hub_command|hub_readback|case_status|zb_cycles|zb_neighbor|case_wait) a=-?[0-9]{1,10} b=-?[0-9]{1,10}"
)
COMMANDS = (b"radio-sample", b"wifi-status", b"zigbee-status", b"matter-status", b"radio-log")
MAX_REPLY = 65536
MAX_SAMPLES = 120


def request(port, command):
    if command not in COMMANDS:
        raise ValueError("Unsupported diagnostic command")
    port.write(command + b"\r")
    deadline = time.monotonic() + 8
    reply = bytearray()
    while time.monotonic() < deadline and len(reply) < MAX_REPLY:
        reply.extend(port.read(min(port.in_waiting or 1, MAX_REPLY - len(reply))))
        # A background task can write an unsolicited line in the same USB
        # packet as the prompt. Never include these bytes in the next reply.
        end = reply.find(PROMPT)
        if end >= 0:
            return bytes(reply[:end]).splitlines()
    raise TimeoutError("Missing or oversized diagnostic reply")


class Filter:
    def __init__(self):
        self.uptime = None
        self.last_seq = -1
        self.boot = 0
        self.token = None

    def records(self, command, lines):
        for line in lines:
            if command == b"radio-log":
                event = EVENT.fullmatch(line)
                if not event:
                    continue
                seq = int(event[1])
                if seq <= self.last_seq:
                    continue
                missing = seq - max(0, self.last_seq) - 1
                if missing > 0:
                    yield f"radio_gap missing={missing} next_seq={seq}"
                self.last_seq = seq
            elif any(pattern.fullmatch(line) for pattern in STATUS[command]):
                if line.startswith(b"radio_boot="):
                    if self.token is not None and self.token != line:
                        self.last_seq = -1
                        self.uptime = None
                        self.boot += 1
                    self.token = line
                    continue
                if line.startswith(b"reset_reason="):
                    uptime = int(line.split(b"uptime_ms=")[1])
                    if self.uptime is not None and uptime < self.uptime:
                        self.last_seq = -1
                        self.boot += 1
                    self.uptime = uptime
            else:
                continue
            yield line.decode("ascii")


def collect(port, samples, interval):
    start = time.monotonic()
    trace = Filter()
    for sample in range(samples):
        if sample:
            time.sleep(interval)
        for command in COMMANDS:
            lines = request(port, command)
            elapsed = time.monotonic() - start
            for record in trace.records(command, lines):
                print(f"t={elapsed:.3f} boot={trace.boot} {record}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial_port")
    parser.add_argument("--console-idle", action="store_true", required=True,
                        help="Confirm an idle LightHome prompt with no pending input")
    parser.add_argument("--samples", type=int, default=1, help="1 to 120 snapshots")
    parser.add_argument("--interval", type=int, default=3, help="1 to 60 seconds between snapshots")
    args = parser.parse_args()
    if not 1 <= args.samples <= MAX_SAMPLES or not 1 <= args.interval <= 60:
        parser.error("Choose 1 to 120 snapshots and 1 to 60 seconds between snapshots")
    import serial

    try:
        port = serial.Serial(port=None, baudrate=115200, timeout=.1, write_timeout=3, exclusive=True)
        configure_console(port, args.serial_port)
        with port:
            synchronize_console(port, idle_confirmed=args.console_idle)
            collect(port, args.samples, args.interval)
    except (OSError, ValueError, serial.SerialException):
        print("USB diagnostics interrupted or no complete console response.", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
