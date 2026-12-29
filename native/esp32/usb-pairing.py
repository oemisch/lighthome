#!/usr/bin/env python3
"""Pair one shared Matter device on the board's isolated issuer over local USB."""
import argparse
import getpass
import json
import re
import sys
import time
import warnings

from console_sync import PROMPT, configure_console, synchronize_console

HIDDEN = b"Matter setup code (hidden; Ctrl-C cancels): "
QUEUED = "Matter operation queued; use fabric-operation-status to check result. No topology change."
NODE = r"([1-9][0-9]{0,19})"
OP = (r"fabric_operation=(idle|running|failed|cancelled|succeeded) mode=([0-4]) "
      r"stage=([0-9]+) trust_step=([0-9]+) cancel_requested=[01](?: peer=" + NODE + ")?")
MAX_NODE = 0xffffffefffffffff


class Refused(Exception):
    pass


def require(ok, message="Keine eindeutige Bestätigung vom ESP."):
    if not ok:
        raise Refused(message)


def one(lines, pattern):
    hits = [m for line in lines if (m := re.fullmatch(pattern, line))]
    require(len(hits) == 1)
    return hits[0]


def receive(port, hidden=False):
    end = time.monotonic() + 12
    data = bytearray()
    while time.monotonic() < end and len(data) < 32768:
        data.extend(port.read(min(1024, port.in_waiting or 1)))
        require(b"ESP-ROM:" not in data and b"Guru Meditation" not in data)
        if hidden:
            require(PROMPT not in data)
            if data.endswith(HIDDEN):
                return []
        elif PROMPT in data:
            # Preserve unsolicited inventory records delivered after the prompt.
            return bytes(data).replace(PROMPT, b"\n").decode("ascii", "replace").splitlines()
    raise Refused("Keine vollständige USB-Antwort.")


def send(port, command):
    port.write(command.encode("ascii") + b"\r")
    return receive(port)


def ledger(lines):
    owner, count = one(lines, "owned local_node=" + NODE + r" reservations=(\d+)/64").groups()
    require(int(owner) <= MAX_NODE and int(count) <= 64)
    peers = {}
    for line in lines:
        if line.startswith("peer="):
            match = one([line], "peer=" + NODE + r" vendor=(\d+) product=(\d+) status=(confirmed|reserved|completion_pending)")
            require(match[1] != owner and int(match[1]) <= MAX_NODE and match[1] not in peers)
            require(int(match[2]) <= 65535 and int(match[3]) <= 65535)
            peers[match[1]] = line
    require(len(peers) == int(count))
    return owner, peers


def expected_health(lines, revision):
    one(lines, f"config revision={revision}")
    topology = json.loads(one(lines, r"\{.*\}")[0])
    require(isinstance(topology,dict))
    lamps, wheels = topology.get("lamps"), topology.get("wheels")
    require(isinstance(lamps,list) and 1 <= len(lamps) <= 16 and
            isinstance(wheels,list) and len(wheels) <= 8)
    mask = 0
    gateway = False
    for i, lamp in enumerate(lamps):
        require(isinstance(lamp,dict) and isinstance(lamp.get("peer"),dict) and
                isinstance(lamp.get("enabled",True),bool))
        kind = lamp["peer"].get("type")
        require(kind in ("matter","tradfri","zigbee"))
        if lamp.get("enabled",True):
            mask |= 1 << i
            gateway |= kind == "tradfri"
    require(mask and any(lamp.get("enabled",True) and lamp["peer"]["type"]=="matter" for lamp in lamps))
    require(all(isinstance(w,dict) and re.fullmatch(NODE,str(w.get("node"))) and
                int(w["node"])<=MAX_NODE for w in wheels))
    return f"Managed fresh lamp mask=0x{mask:04x} subscribed wheel mask=0x{(1<<len(wheels))-1:02x}", gateway


def preflight(port, revision, *, reviewing=False):
    expected, gateway = expected_health(send(port,"config-show"),revision)
    if gateway:
        one(send(port,"gateway-status"),"gateway_record=1")
    one(send(port, "config-plan-status"), "config_plan=(none|expired; replan)")
    one(send(port, "boot-plan-status"), "boot_plan=(none|expired; replan)")
    boot = send(port, "boot-status")
    one(boot, r"vault_available=1 protected_hmac_key=1 flash_encryption=[01] secure_boot=[01] record=1 armed=1")
    one(boot, "boot_origin=imported")
    one(boot, "boot_auto_color=1 zigbee_resume=1")
    status = send(port, "matter-status")
    if reviewing and any(line.startswith("Matter route running=0 ") for line in status):
        one(status, r"Matter route running=0 stop_requested=[01] result=-?\d+")
    else:
        one(status, "Matter route running=1 stop_requested=0 result=0")
        one(status, expected)
    owner, peers = ledger(send(port, "fabric-peers"))
    require((reviewing or len(peers) < 64) and all(v.endswith("status=confirmed") for v in peers.values()),
            "Reservierungen oder ungeklärte Kopplung prüfen.")
    return owner, peers


def wait_result(port, mode, evidence):
    for _ in range(240):
        lines = send(port, "fabric-operation-status")
        evidence.extend(line for line in lines if line.startswith(("Matter inventory", "Matter endpoint:")))
        require(len(evidence) <= 34)
        state, actual, stage, trust, node = one(lines, OP).groups()
        require(actual == str(mode))
        if state == "running":
            time.sleep(1)
            continue
        if state == "failed" and mode == 0:
            if stage == "4":
                print("Gerätesuche ohne eindeutiges erreichbares Ziel. Kopplungsfenster und Netzwerk prüfen.")
            if stage == "7" and trust in ("4", "7"):
                print("Die Quellen für Zertifikatssperrlisten konnten nicht abgerufen werden. "
                      "Mit dcl-status den letzten HTTPS-Abruf prüfen.")
        require(state == "succeeded" and node and int(node) <= MAX_NODE,
                f"Vorgang unbestätigt (Stufe {stage}, Prüfung {trust}). Vor Wiederholung fabric-peers prüfen.")
        return node
    raise Refused("Zeitlimit. Vorgangsstatus und fabric-peers prüfen, nicht erneut koppeln.")


def inspect(port, owner, node):
    lines = send(port, "fabric-inspect " + node)
    one(lines, re.escape(QUEUED))
    evidence = [s for s in lines if s.startswith(("Matter inventory", "Matter endpoint:"))]
    require(wait_result(port, 3, evidence) == node)
    ids = f"local_node={owner} peer={node}"
    count = int(one(evidence, f"Matter inventory: {ids} endpoints=([0-9]+)")[1])
    require(0 < count <= 32 and len(evidence) == count + 2)
    one(evidence, rf"Matter inventory complete: {ids} \(topology unchanged\)")
    found = set()
    for line in evidence[1:-1]:
        endpoint = one([line], rf"Matter endpoint: {ids} endpoint=(\d+) onoff=[01] level=[01] switch=[01] "
                       r"color=[01] temperature=(yes|no|unknown) rgb=(yes|no|unknown) verified=(white|rgb|level|outlet|none)")
        number = int(endpoint[1])
        require(number <= 65534 and number not in found)
        found.add(number)
    return evidence


def submit(port, code):
    port.write(b"fabric-pair\r")
    try:
        receive(port, hidden=True)
        port.write(code + b"\r")
        port.flush()
        one(receive(port), re.escape(QUEUED))
    except BaseException:
        port.write(b"\x03")
        raise


def restore(port, revision):
    expected, _ = expected_health(send(port,"config-show"),revision)
    for _ in range(180):
        status = send(port, "matter-status")
        if "Matter route running=1 stop_requested=0 result=0" in status:
            if expected in status:
                return
        elif any(s.startswith("Matter route running=0 ") for s in status):
            one(send(port, "config-show"), f"config revision={revision}")
            one(send(port, f"boot-start {revision}"), r"Saved controller starting \(matching Wi-Fi and revision\)\.")
        time.sleep(1)
    raise Refused("Wiederanlauf nicht bestätigt. matter-status und boot-status prüfen.")


def pause(port, revision, before):
    one(send(port, "matter-stop"), r"Matter route stop requested; wait for stopped status\.")
    for _ in range(20):
        time.sleep(.5)
        if any(s.startswith("Matter route running=0 ") for s in send(port, "matter-status")):
            break
    else:
        raise Refused("Steuerung nicht angehalten.")
    require(ledger(send(port, "fabric-peers")) == before)
    one(send(port, "config-show"), f"config revision={revision}")
    one(send(port, "fabric-check"), "issuer_check=passed source=stored persisted=0")


def newly_confirmed(previous, current):
    owner, peers = current
    require(owner == previous[0] and len(peers) == len(previous[1]) + 1,
            "Kein eindeutiges neues Gerät. Kopplungsstatus prüfen.")
    require(all(peers.get(k) == v for k,v in previous[1].items()),
            "Bisherige Gerätezuordnung hat sich geändert.")
    node, = peers.keys() - previous[1].keys()
    require(peers[node].endswith("status=confirmed"), "Kopplung noch nicht bestätigt.")
    return node


def reinspect(port, revision, previous, current):
    """Only read a single confirmed addition to a pinned controller inventory."""
    node = newly_confirmed(previous, current)
    require(preflight(port, revision, reviewing=True) == current)
    operation = one(send(port, "fabric-operation-status"), OP)
    require(operation[1] != "running", "ESP-Vorgang läuft noch.")
    # A previous USB interruption can leave the lamp controller stopped.
    # Never restart an unrecognized configuration, or stop a pairing worker.
    try:
        if any(s.startswith("Matter route running=0 ") for s in send(port, "matter-status")):
            one(send(port, "fabric-check"), "issuer_check=passed source=stored persisted=0")
        else:
            pause(port, revision, current)
        require(ledger(send(port, "fabric-peers")) == current)
        evidence = inspect(port, current[0], node)
        require(ledger(send(port, "fabric-peers")) == current)
        return evidence
    finally:
        restore(port, revision)


def pair(port, revision, before, code):
    try:
        pause(port, revision, before)
        one(send(port, f"commission-time-set {int(time.time())}"),
            r"Commissioning UTC established for this boot for 20 minutes\. Verify this was the correct time\.")
        stamp = one(send(port, "commission-time-status"), r"commission_trusted_utc=(\d+)")[1]
        require(abs(time.time() - int(stamp)) < 3)
        try:
            submit(port, code)
        finally:
            if isinstance(code, bytearray):
                code[:] = bytes(len(code))
        node = wait_result(port, 0, [])
        owner, peers = ledger(send(port, "fabric-peers"))
        require(newly_confirmed(before, (owner, peers)) == node)
        print("Kopplung bestätigt. Geräteprüfung folgt. Keine Konfigurationsänderung.", flush=True)
        return inspect(port, owner, node)
    finally:
        restore(port, revision)
        print("Bisherige Steuerung mit frischem Lampenwert bestätigt.", flush=True)


class Parser(argparse.ArgumentParser):
    def error(self, message):
        super().error("Optionen prüfen. Kopplungscode nur verdeckt eingeben.")


def main():
    parser = Parser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--port", required=True)
    parser.add_argument("--console-idle", action="store_true", required=True)
    parser.add_argument("--expected-revision", type=int, required=True)
    parser.add_argument("--pair", action="store_true")
    parser.add_argument("--verified-host-clock", action="store_true")
    args = parser.parse_args()
    require(args.pair == args.verified_host_clock and 0 < args.expected_revision < 2**64,
            "Kopplung erfordert eine verifizierte Systemzeit und die aktuelle Revision.")
    import serial
    port = serial.Serial(port=None, baudrate=115200, timeout=.1, write_timeout=3, exclusive=True)
    configure_console(port, args.port)
    with port:
        synchronize_console(port, True)
        time.sleep(.25)
        port.reset_input_buffer()
        before = preflight(port, args.expected_revision)
        print(f"ESP bereit. Bestätigte Geräte der eigenen Matter-Identität: {len(before[1])}.")
        if not args.pair:
            return
        require(sys.stdin.isatty(), "Lokales Terminal erforderlich.")
        with warnings.catch_warnings():
            warnings.simplefilter("error", getpass.GetPassWarning)
            code = bytearray(getpass.getpass("Neuer Matter-Freigabecode (verdeckt): "), "ascii")
        try:
            require(re.fullmatch(rb"[0-9]{11}", code), "Elf Ziffern erforderlich.")
            require(preflight(port, args.expected_revision) == before)
            evidence = pair(port, args.expected_revision, before, code)
        finally:
            code[:] = bytes(len(code))
        for line in evidence:
            print(line)


if __name__ == "__main__":
    try:
        main()
    except Refused as exc:
        sys.exit(str(exc))
    except (OSError, EOFError, ValueError, getpass.GetPassWarning, KeyboardInterrupt):
        sys.exit("Eingabe oder USB unterbrochen. Vor Wiederholung Steuerung und Kopplungsstatus prüfen.")
