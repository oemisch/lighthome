#!/usr/bin/env python3
"""Inspect one spare device. Optional temporary pause of the saved Matter worker."""
import argparse
import json
from pathlib import Path
import re
import runpy
import sys
import time

from console_sync import PROMPT, configure_console, synchronize_console

ID = r"([0-9a-f]{16})"
ONE = r"join_result=one short=(0x[0-9a-f]{4}) ieee=" + ID
NETWORK = r"Zigbee network: coordinator=" + ID + " pan=" + ID
FAILED = "Zigbee probe incomplete; no capability verified"


class Refused(Exception):
    pass


def require(ok, message="Antwort des ESP nicht eindeutig. Vorgang abgebrochen."):
    if not ok:
        raise Refused(message)


def ask(port, command, pattern, timeout=6, asynchronous=False):
    """The ZDO callback may arrive on either side of the ordinary prompt."""
    port.write(command.encode("ascii")+b"\r")
    data = bytearray()
    end = time.monotonic()+timeout
    while time.monotonic()<end and len(data)<24576:
        data.extend(port.read(min(1024,port.in_waiting or 1)))
        if PROMPT not in data:
            continue
        lines = data.replace(PROMPT,b"\n").decode("ascii","replace").split("\n")[:-1]
        matches = [m for line in lines if (m:=re.fullmatch(pattern,line.rstrip("\r")))]
        if matches:
            require(len(matches)==1)
            return matches[0]
        if not asynchronous:
            break
    raise Refused("Keine bestätigte Antwort auf "+command.split()[0]+".")


def identity(port):
    return ask(port,"zigbee-network-identity",NETWORK).groups()


def preflight(port):
    ask(port,"matter-status",r"Matter route running=0 stop_requested=[01] result=-?\d+")
    ask(port,"zigbee-status",r"zigbee_started=1 stack_running=1 network_ready=1 resume_only=[01] startup_failure=0 channel=(?:1[1-9]|2[0-6])")
    network = identity(port)
    require(all(int(v,16) not in (0,2**64-1) for v in network))
    return network


USB = runpy.run_path(str(Path(__file__).with_name("usb-pairing.py")))
TRANSFER = runpy.run_path(str(Path(__file__).with_name("topology-transfer.py")))


def lines_for(port, command):
    port.write(command.encode("ascii")+b"\r")
    data = bytearray()
    end = time.monotonic()+26
    while time.monotonic()<end and len(data)<24576:
        data.extend(port.read(min(1024,port.in_waiting or 1)))
        if PROMPT in data:
            return bytes(data).split(PROMPT,1)[0].decode("ascii","replace").splitlines()
    raise Refused("Unvollständige Konsolenantwort.")


def topology(text):
    obj = json.loads(text,object_pairs_hook=TRANSFER["unique_object"],
                     parse_constant=TRANSFER["reject_constant"])
    require(isinstance(obj,dict) and isinstance(obj.get("lamps"),list)
            and isinstance(obj.get("wheels"),list))
    return obj


def baseline(port, role, expected):
    lines = lines_for(port,"config-show")
    require(lines.count(f"config revision={expected}")==1,"Konfigurationsversion stimmt nicht überein.")
    records = [line for line in lines if line.lstrip().startswith("{")]
    require(len(records)==int(expected!=0))
    current = topology(records[0]) if records else {"lamps":[],"wheels":[]}
    require(len(current["lamps"])<16 and all(entry["id"]!=role for entry in current["lamps"]),
            "Rolle bereits vorhanden oder Geräteliste voll.")
    ask(port,"config-plan-status",r"config_plan=(?:none|expired; replan)")
    return current


def last(port):
    match = ask(port,"zigbee-join-result",ONE+r"|join_result=(empty|unresolved|ambiguous)")
    require(match[3]!="ambiguous","Mehrere oder widersprüchliche Anmeldungen. Keine Auswahl.")
    return match.groups()[:2] if match[1] else None


def admit(port):
    try:
        ask(port,"zigbee-join","60-second lab join window: ESP_OK")
        print("Beitritt für ein freies Gerät geöffnet. Maximal 60 Sekunden.",flush=True)
        end = time.monotonic()+60
        while time.monotonic()<end:
            time.sleep(.5)
            if last(port):
                break
    finally:
        try:
            ask(port,"zigbee-close","close join window: ESP_OK")
        except Exception:
            raise Refused("Schließen nicht bestätigt. 60 Sekunden ab Öffnung abwarten und Zigbee prüfen.") from None
    return last(port)


def inspect(port, network, device):
    require(device,"Keine eindeutige Anmeldung gefunden.")
    address, ieee = device
    require(1<=int(address,16)<=0xfff7 and ieee!=network[0] and 0<int(ieee,16)<2**64-1)
    response = ask(port,"zigbee-endpoints "+address,
                   "Zigbee active endpoints: ieee="+ieee+r"((?: [0-9]{1,3})+)",17,True)
    endpoints = list(map(int,response[1].split()))
    require(1<=len(endpoints)<=16 and len(set(endpoints))==len(endpoints) and all(1<=e<=240 for e in endpoints))
    targets = []
    for ep in endpoints:
        desc = ask(port,f"zigbee-inspect {address} {ep}",
                   f"Zigbee endpoint: ieee={ieee} endpoint={ep} "+r"onOff=([01]) level=([01]) colorCluster=([01])",17,True)
        if desc[1]=="1":
            targets.append((ep,desc[2]=="1",desc[3]=="1"))
    require(len(targets)==1,"Kein eindeutiger schaltbarer Endpunkt. Manuell prüfen.")
    ep, level, color = targets[0]
    require(not color or level,"Ungewöhnliche Farbfunktionen. Manuell prüfen.")
    profiles = ("rgb","white") if color else ("level",) if level else ("outlet",)
    for profile in profiles:
        expected = (f"Zigbee probe: coordinator={network[0]} pan={network[1]} ieee={ieee} "
                    f"endpoint={ep} profile={profile} verified=1")
        result = ask(port,f"zigbee-probe {address} {ep} {profile}",re.escape(expected)+"|"+re.escape(FAILED),19)
        if result[0]==expected:
            require(identity(port)==network and last(port)==device,"Netz oder Gerätezuordnung geändert.")
            return {"peer":{"type":"zigbee","ieee":ieee},"endpoint":ep,"profile":profile}
    raise Refused("Keine bestätigten Messwerte für das Geräteprofil.")


def verify_append(lines, base, expected, role, lamp):
    marker = "Candidate topology to be applied:"
    require(lines.count(marker)==1 and lines.index(marker)+1<len(lines))
    raw = lines[lines.index(marker)+1]
    candidate = topology(raw)
    require(candidate=={**base,"lamps":[*base["lamps"],{"id":role,**lamp}]},
            "Der Entwurf enthält unerwartete Änderungen.")
    revision,changed,summary,effective,digest = TRANSFER["verify_plan"](lines,raw.encode("ascii"))
    counts = f"lamps={len(base['lamps'])+1} wheels={len(base['wheels'])} diff.colorProfile=0"
    require(revision==expected and changed and summary.endswith(counts))
    return summary,effective,digest


def stage(port, role, lamp, base, revision, device, network):
    require(baseline(port,role,revision)==base,"Konfiguration hat sich geändert.")
    require(identity(port)==network and last(port)==device)
    command = f"zigbee-plan {revision} {role} {device[0]} {lamp['endpoint']} {lamp['profile']}"
    lines = lines_for(port,command)
    summary,effective,digest = verify_append(lines,base,revision,role,lamp)
    print(summary, effective, "plan.sha256="+digest, sep="\n")
    print("Plan für fünf Minuten vorgemerkt. Keine Konfiguration übernommen.")


def running_controller(port, revision):
    """Require all enabled lamps and mapped wheels on the saved controller."""
    peers = USB["preflight"](port, revision)
    send, one = USB["send"], USB["one"]
    saved = one(send(port, "boot-status"), r"boot_passive_node=(0|[1-9][0-9]{0,19})")[1]
    require(int(saved) <= USB["MAX_NODE"])
    status = send(port, "matter-status")
    one(status, "wheel_trial_position=0 remaining_ms=0")
    one(status, f"passive_wheel_live={int(saved!='0')} passive_events="+r"\d+")
    one(send(port, "zigbee-status"),
        r"zigbee_started=1 stack_running=1 network_ready=1 resume_only=1 startup_failure=0 channel=(?:1[1-9]|2[0-6])")
    return peers, saved


def restore_controller(port, revision, before):
    send, one = USB["send"], USB["one"]
    peers, saved = before
    try:
        # A staged append has not changed the active revision. Never restart
        # on a different revision or with a different saved observer.
        one(send(port, "config-show"), f"config revision={revision}")
        one(send(port, "boot-status"), f"boot_passive_node={saved}")
        USB["restore"](port, revision)
        require(USB["ledger"](send(port, "fabric-peers")) == peers)
        print("Matter-Steuerung mit frischem Lampenwert wieder aktiv.", flush=True)
        if saved != "0":
            for _ in range(90):
                status = send(port, "matter-status")
                if any(re.fullmatch(r"passive_wheel_live=1 passive_events=\d+", line) for line in status):
                    one(status,"Managed fresh lamp mask=0x0001 subscribed wheel mask=0x00")
                    print("Passives Rad-Abo wieder aktiv.", flush=True)
                    return
                time.sleep(1)
            raise Refused("Rad-Abo noch nicht bestätigt. matter-status prüfen.")
    except (USB["Refused"], OSError, TimeoutError) as error:
        raise Refused("Wiederanlauf nicht bestätigt. boot-status und matter-status prüfen.") from error


def inspect_running(port, args):
    rev = args.expected_revision
    before = running_controller(port, rev)
    if args.check_only:
        print("Zigbee bereit, Matter aktiv. Kein Beitritt geöffnet und keine Steuerung pausiert.")
        return
    if args.stage_role:
        base = baseline(port, args.stage_role, rev)
    # Admission and join-result are valid while the coordinator and Matter
    # are both running. Only descriptor/probe operations need exclusivity.
    device = admit(port) if args.join_spare else last(port)
    require(device, "Keine eindeutige Anmeldung. Steuerung unverändert.")
    require(running_controller(port, rev) == before, "Steuerung geändert. Keine Pause.")
    try:
        USB["pause"](port, rev, before[0])
        network = preflight(port)
        require(last(port) == device, "Gerätezuordnung geändert.")
        lamp = inspect(port, network, device)
        print("Endpunkt",lamp["endpoint"],"bestätigtes Profil",lamp["profile"])
        if args.stage_role:
            stage(port,args.stage_role,lamp,base,rev,device,network)
    finally:
        restore_controller(port,rev,before)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("--console-idle",action="store_true",required=True)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check-only",action="store_true")
    mode.add_argument("--last",action="store_true")
    mode.add_argument("--join-spare",action="store_true",help="Allow Zigbee admission on the isolated ESP for up to 60 seconds")
    parser.add_argument("--resume-controller",action="store_true",
                        help="Check a running saved controller and resume it after spare inspection")
    parser.add_argument("--stage-role")
    parser.add_argument("--expected-revision",type=int,default=0)
    args = parser.parse_args()
    if args.resume_controller and args.expected_revision == 0:
        parser.error("--resume-controller requires --expected-revision")
    if not 0<=args.expected_revision<2**64-1 or (args.expected_revision and not (args.stage_role or args.resume_controller)):
        parser.error("Choose an applicable revision and --stage-role")
    if args.stage_role is not None and (args.check_only or not re.fullmatch("[a-z][a-z0-9-]{0,39}",args.stage_role)):
        parser.error("Choose a valid role and either --last or --join-spare")
    import serial
    port = serial.Serial(port=None,baudrate=115200,timeout=.1,write_timeout=3,exclusive=True)
    configure_console(port,args.port)
    with port:
        synchronize_console(port,True)
        if args.resume_controller:
            inspect_running(port,args)
            return
        network = preflight(port)
        if args.check_only:
            print("Koordinator bereit. Matter-Steuerung gestoppt. Beitritt unverändert.")
            return
        if args.stage_role:
            base = baseline(port,args.stage_role,args.expected_revision)
        device = admit(port) if args.join_spare else last(port)
        lamp = inspect(port,network,device)
        print("Endpunkt",lamp["endpoint"],"bestätigtes Profil",lamp["profile"])
        if args.stage_role:
            stage(port,args.stage_role,lamp,base,args.expected_revision,device,network)


if __name__=="__main__":
    try:
        main()
    except (Refused, USB["Refused"]) as error:
        sys.exit(str(error))
    except (OSError,ValueError,TimeoutError):
        sys.exit("USB oder Planprüfung fehlgeschlagen. Keine Konfiguration übernommen.")
