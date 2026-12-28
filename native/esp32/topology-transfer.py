#!/usr/bin/env python3
"""Stage a local credential-free topology on the explicitly selected ESP USB
console. Does not apply or restart anything; the board performs validation.
Requires pyserial from the ESP-IDF Python environment.
"""
import argparse
import hashlib
import json
import re
import sys
import time
from pathlib import Path
from console_sync import synchronize_console, wait_for

MAX_BYTES = 8192
SUMMARY = re.compile(r"config plan base=(\d+) changed=([01]) lamps=(\d+) wheels=(\d+) diff\.colorProfile=([01])")


def unique_object(items):
    result = {}
    for key, value in items:
        if key in result:
            raise ValueError("duplicate key")
        result[key] = value
    return result


def reject_constant(_):
    raise ValueError("invalid number")


def pack(raw):
    if len(raw) > 256 * 1024:
        raise ValueError("oversized input")
    obj = json.loads(raw, object_pairs_hook=unique_object, parse_constant=reject_constant)
    if not isinstance(obj, dict):
        raise ValueError("expected topology object")
    # Compact ASCII for the board's bounded hidden single-line prompt. Unknown
    # fields are rejected by the authoritative Rust parser on the board.
    result = json.dumps(obj, ensure_ascii=True, separators=(",", ":"), allow_nan=False).encode("ascii")
    if len(result) > MAX_BYTES:
        raise ValueError("topology exceeds board limit")
    return result


def verify_plan(lines, candidate):
    """Only print whitelisted status and an exact candidate echo; do not dump
    arbitrary serial data, which might contain other interaction output.
    """
    for index, line in enumerate(lines):
        match = SUMMARY.fullmatch(line)
        if not match:
            continue
        if index + 4 >= len(lines) or lines[index + 2] != "Candidate topology to be applied:":
            continue
        effective = lines[index + 1]
        if not effective.startswith("effective.colorProfile="):
            continue
        curve = json.loads(effective.split("=", 1)[1])
        if not isinstance(curve, dict) or set(curve) != {"warmKelvin", "brightKelvin", "gamma", "rgbSplit", "rgb"}:
            continue
        if lines[index + 3].encode("ascii") != candidate:
            continue
        digest = hashlib.sha256(candidate).hexdigest()
        if lines[index + 4] != f"plan.sha256={digest}":
            continue
        return (int(match.group(1)), match.group(2) == "1", line, effective, digest)
    raise ValueError("plan rejected or candidate echo does not match")


def stage(port, candidate, idle_confirmed=False):
    synchronize_console(port, idle_confirmed)
    port.write(b"config-plan\r")
    wait_for(port, b"Candidate topology JSON (single line) (hidden; Ctrl-C cancels): ")
    for i in range(0, len(candidate), 32):
        port.write(candidate[i:i+32])
        port.flush()
        time.sleep(0.02)
    port.write(b"\r")
    until = time.monotonic() + 30
    window = bytearray()
    while time.monotonic() < until:
        window.extend(port.read(1))
        if len(window) > 24 * 1024:
            raise ValueError("unexpected console output size")
        if window.endswith(b"lighthome> "):
            lines = window.decode("ascii", errors="replace").splitlines()
            return verify_plan(lines, candidate)
    raise TimeoutError("plan result not received")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial_port")
    parser.add_argument("topology", type=Path)
    parser.add_argument("--console-idle", action="store_true",
                        help="Allow Enter fallback only after visually confirming a blank ordinary board prompt")
    args = parser.parse_args()
    with args.topology.open("rb") as source:
        candidate = pack(source.read(256 * 1024 + 1))
    import serial
    port = serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=3)
    port.dtr = False
    port.rts = False
    port.port = args.serial_port
    with port:
        try:
            revision, changed, summary, effective, digest = stage(port, candidate, args.console_idle)
        except Exception:
            # No apply ever occurs. Cancel a pending hidden prompt if necessary.
            port.write(b"\x03")
            raise
    print(summary)
    print(effective)
    print("Candidate exactly matches the local file (compact JSON):")
    print(candidate.decode("ascii"))
    if changed:
        print(f"Review the plan; separately use config-apply {revision} {digest} on the board (within 5 minutes), or config-cancel.")
    else:
        print("No changes to apply.")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception:
        print("Topology plan failed. Verify the stopped board, serial port, JSON, and config-show. Use --console-idle only after inspecting a blank ordinary prompt.", file=sys.stderr)
        sys.exit(1)
