#!/usr/bin/env python3
"""Pipe a separately commissioned, OFFLINE lab fabric to the ESP USB console.
Never prints the export, sends secrets as command arguments, or stores them.
Requires pyserial (included in the ESP-IDF Python environment).
"""
import argparse
import ipaddress
import json
import re
import sys
import time

from console_sync import configure_console, synchronize_console, wait_for

PROMPTS = (
    ("Lab controller private key (hex)", "privateKey", 32, 32),
    ("Lab fabric IPK (hex)", "identityProtectionKey", 16, 16),
    ("Lab RCAC (Matter TLV hex)", "rootCert", 1, 400),
    ("Lab controller NOC (Matter TLV hex)", "operationalCert", 1, 400),
    ("Lab ICAC (Matter TLV hex or empty)", "intermediateCert", 0, 400),
)


def parse_export(raw, role):
    data = json.loads(raw)
    node = int(data["localNodeId"])
    peer = int(data["peers"][role])
    vendor = int(data["vendorId"])
    if not (0 < node <= 0xFFFFFFEFFFFFFFFF and 0 < peer <= 0xFFFFFFEFFFFFFFFF
            and node != peer and 0 < vendor <= 65535):
        raise ValueError("invalid identifiers")
    fields = []
    for _, key, minimum, maximum in PROMPTS:
        value = data.get(key, "") if minimum == 0 else data[key]
        if (not isinstance(value, str) or not re.fullmatch(r"[a-fA-F0-9]*", value)
                or len(value) % 2 or not minimum <= len(value)//2 <= maximum):
            raise ValueError("invalid credential field")
        fields.append(value)
    return node, peer, vendor, fields


def unicast(address):
    value = ipaddress.IPv6Address(address)
    if value.is_multicast or value.is_unspecified or value.ipv4_mapped or value.scope_id is not None:
        raise ValueError("use unicast IPv6 with no scope suffix")
    return value


def route_target(raw, wheel_peer, zigbee_mask, role, address, port, endpoint, position, profile):
    """Build only public, validated route fields; secrets remain in the pipe."""
    if not 0 <= zigbee_mask <= 7:
        raise ValueError("Zigbee position mask must be 0..7")
    if role is None:
        if not zigbee_mask or any(x is not None for x in (address, endpoint, position)):
            raise ValueError("a route needs at least one target")
        return ""
    if (address is None or endpoint is None or position is None
            or not 1 <= port <= 65535 or not 1 <= endpoint <= 65535
            or not 1 <= position <= 3 or zigbee_mask & (1 << (position-1))
            or profile not in ("white", "level", "outlet")):
        raise ValueError("invalid or overlapping Matter position")
    _, target, _, _ = parse_export(raw, role)
    if target == wheel_peer:
        raise ValueError("wheel cannot be its own lamp")
    return f" {unicast(address)} {port} {target} {endpoint} {position} {profile}"


def command_for(action, address, port, peer, endpoint, node, vendor, target="", bridge_revision=None):
    """Build public console arguments only; boot-plan/matter-run use a revision."""
    if action == "monitor-zigbee":
        if target or bridge_revision is None or not 1 <= bridge_revision < 2**64:
            raise ValueError("monitor-zigbee requires a positive bridge revision")
        target = f" {bridge_revision}"
    elif bridge_revision is not None:
        raise ValueError("bridge revision only applies to monitor-zigbee")
    if action in ("managed", "boot-plan"):
        command = "matter-run" if action == "managed" else "boot-plan"
        return f"{command} {endpoint} {node} {vendor}\r"
    return f"matter-power {address} {port} {peer} {endpoint} {action} {node} {vendor}{target}\r"


def matching_boot_plan(line, revision):
    match = re.fullmatch(r"boot plan revision=(\d+) zigbee_resume=[01] credentials=validated plan_id=([0-9a-f]{64}); apply explicitly \(no restart\)", line)
    return match.group(2) if match and int(match.group(1)) == revision else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--offline-lab-fabric", action="store_true", required=True,
                        help="confirm a new isolated lab identity; no running controller uses it")
    parser.add_argument("serial_port")
    parser.add_argument("ipv6")
    parser.add_argument("role")
    parser.add_argument("endpoint", type=int)
    parser.add_argument("action", choices=("read", "on", "off", "watch", "white", "rgb", "monitor", "monitor-bridge", "monitor-zigbee", "up", "down", "toggle", "route", "managed", "boot-plan"))
    parser.add_argument("--port", type=int, default=5540)
    parser.add_argument("--bridge-revision", type=int)
    parser.add_argument("--target-role")
    parser.add_argument("--target-ipv6")
    parser.add_argument("--target-port", type=int, default=5540)
    parser.add_argument("--target-endpoint", type=int)
    parser.add_argument("--target-position", type=int)
    parser.add_argument("--target-profile", choices=("white","level","outlet"), default="white")
    parser.add_argument("--console-idle", action="store_true",
                        help="Allow Enter fallback only after visually confirming a blank ordinary board prompt")
    args = parser.parse_args()
    address = unicast(args.ipv6)
    detached = args.action in ("route", "managed", "monitor", "monitor-bridge", "monitor-zigbee")
    if ((args.action not in ("route","managed","boot-plan") and not 1 <= args.endpoint <= 65535)
            or (args.action in ("managed","boot-plan") and not 1 <= args.endpoint < 2**64)
            or not 1 <= args.port <= 65535 or sys.stdin.isatty()):
        parser.error("use an IPv6 unicast address (no %scope), valid endpoint/port, and a pipe")
    raw = sys.stdin.buffer.read(64 * 1024 + 1)
    if len(raw) > 64 * 1024:
        raise ValueError("oversized export")
    node, peer, vendor, fields = parse_export(raw, args.role)
    target = ""
    if args.action == "route":
        target = route_target(raw,peer,args.endpoint,args.target_role,args.target_ipv6,
                              args.target_port,args.target_endpoint,args.target_position,args.target_profile)
    elif any(x is not None for x in (args.target_role,args.target_ipv6,args.target_endpoint,args.target_position)):
        parser.error("target options require route action")
    del raw
    command = command_for(args.action,address,args.port,peer,args.endpoint,node,vendor,target,args.bridge_revision)
    import serial
    port = serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=3)
    configure_console(port, args.serial_port)
    with port:
        synchronize_console(port, args.console_idle)
        port.write(command.encode("ascii"))
        prompts_done=False
        try:
            for (prompt, _, _, _), value in zip(PROMPTS, fields):
                wait_for(port, (prompt + " (hidden; Ctrl-C cancels): ").encode())
                # Slow chunks to avoid overrunning the USB-JTAG console buffer.
                for i in range(0, len(value), 32):
                    port.write(value[i:i+32].encode("ascii"))
                    port.flush()
                    time.sleep(0.02)
                port.write(b"\r")
            prompts_done=True
            # Whitelist result lines; never print raw serial data.
            until = time.monotonic() + 100
            success = False
            pending = bytearray()
            while time.monotonic() < until:
                char = port.read(1)
                if not char:
                    continue
                pending.extend(char)
                if args.action=="route" and pending.endswith(b"Matter route ready"):
                    print("Matter route ready",flush=True)
                    return 0
                if pending.endswith(b"lighthome> "):
                    if not detached: return 0 if success else 1
                    pending.clear()
                if char not in (b"\r", b"\n"):
                    if len(pending) > 1024:
                        del pending[:-512]
                    continue
                line = pending.decode("ascii", errors="ignore").strip()
                pending.clear()
                plan_id=matching_boot_plan(line,args.endpoint) if args.action=="boot-plan" else None
                if plan_id:
                    print(line,flush=True)
                    print(f"Review, then separately use boot-apply {args.endpoint} {plan_id} within five minutes.",flush=True)
                    success=True
                if args.action in ("managed","monitor","monitor-bridge", "monitor-zigbee") and re.fullmatch(r"Matter controller started lamps=\d+ wheels=\d+ \(connecting\)",line):
                    print(line,flush=True)
                    return 0
                if detached:
                    failed=re.search(r"Matter route failed \(stage (-?\d+)\)",line)
                    if failed:
                        print("Matter route failed (stage "+failed.group(1)+")",flush=True)
                        return 1
                if re.fullmatch(
                    r"Matter (?:OnOff readback=[01]|RGB read completed|RGB on=[01] level=\d+ mode=\d+ first=\d+ second=\d+ range=\d+-\d+|white test completed|white on=[01] level=\d+ mired=\d+ range=\d+-\d+|wheel watch completed|wheel endpoint=\d+ kind=\d+ count=\d+|wheel subscribed \(max interval=\d+\); turn/press for 60 seconds\.|task stack remaining=\d+ bytes|request failed \(stage -?\d+\)|UDP send failed errno=\d+|CASE failed reason=(?:timeout|transport|no_shared_fabric|authentication|other))",
                    line,
                ):
                    print(line, flush=True)
                    if line.startswith("Matter OnOff readback=") or line in ("Matter wheel watch completed", "Matter white test completed", "Matter RGB read completed"):
                        success = True
                    if line.startswith("Matter request failed"):
                        return 1
            raise TimeoutError("Matter result not received")
        except Exception:
            # For a detached route, explicitly tell the operator how to stop
            # it rather than sending raw input into its now-idle console.
            if not detached or not prompts_done: port.write(b"\x03")
            else: print("If the route started, use matter-status / matter-stop on the board.",file=sys.stderr)
            raise


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception:
        print("Lab transfer failed. Check the local lab export, board console, Wi-Fi and address. Use --console-idle only after inspecting a blank ordinary prompt.", file=sys.stderr)
        sys.exit(1)
