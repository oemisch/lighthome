"""Public synthetic firmware replies only. Never supply setup material."""
import importlib.util
from pathlib import Path
import sys
import json
import unittest
from unittest.mock import patch, call

root = Path(__file__).parents[1]
sys.path.insert(0,str(root))
spec = importlib.util.spec_from_file_location("usb_pair",root/"usb-pairing.py")
usb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(usb)

EMPTY = ["owned local_node=10 reservations=0/64"]
CONFIRMED = ["owned local_node=10 reservations=1/64", "peer=20 vendor=1 product=2 status=confirmed"]
FIRST = "Matter inventory: local_node=10 peer=20 endpoints=1"
ROW = "Matter endpoint: local_node=10 peer=20 endpoint=1 onoff=1 level=1 switch=0 color=1 temperature=yes rgb=yes verified=rgb"
END = "Matter inventory complete: local_node=10 peer=20 (topology unchanged)"
DONE = "fabric_operation=succeeded mode=3 stage=18 trust_step=0 cancel_requested=0 peer=20"
STOPPED = ["Matter route running=0 stop_requested=1 result=4"]
ACTIVE = ["Matter route running=1 stop_requested=0 result=0", "Managed fresh lamp mask=0x0001 subscribed wheel mask=0x00"]


class PairTest(unittest.TestCase):
    def test_pairing_failure_guidance_is_stage_specific(self):
        for stage, trust, phrase in [(4,0,"Gerätesuche"), (7,4,"Sperrlisten"),
                                     (7,7,"Sperrlisten"), (7,2,None)]:
            reply = f"fabric_operation=failed mode=0 stage={stage} trust_step={trust} cancel_requested=0"
            with patch.object(usb,"send",return_value=[reply]) as send, patch("builtins.print") as output:
                with self.assertRaisesRegex(usb.Refused,"fabric-peers"):
                    usb.wait_result(None,0,[])
                send.assert_called_once_with(None,"fabric-operation-status")
                if phrase:
                    self.assertIn(phrase.lower(),output.call_args.args[0].lower())
                else:
                    output.assert_not_called()

    def test_inventory(self):
        with patch.object(usb, "send", side_effect=[[usb.QUEUED,FIRST],[ROW,END,DONE]]):
            self.assertEqual(usb.inspect(None, "10","20"), [FIRST,ROW,END])
        for bad in ([ROW.replace("peer=20", "peer=30"),END,DONE], [ROW,DONE],
                    [ROW,END,DONE.replace("mode=3","mode=0")], [ROW,ROW,END,DONE]):
            with patch.object(usb,"send",side_effect=[[usb.QUEUED,FIRST],bad]):
                with self.assertRaises(usb.Refused):
                    usb.inspect(None,"10","20")

    def test_ledger(self):
        self.assertEqual(usb.ledger(EMPTY),("10",{}))
        self.assertEqual(usb.ledger(CONFIRMED)[1]["20"],CONFIRMED[1])
        for bad in (CONFIRMED[:1], CONFIRMED+[CONFIRMED[1]], EMPTY+[CONFIRMED[1]],
                    [CONFIRMED[0], CONFIRMED[1].replace("peer=20","peer=10")]):
            with self.assertRaises(usb.Refused):
                usb.ledger(bad)

    def test_newly_confirmed_requires_one_addition_and_unchanged_peers(self):
        previous = usb.ledger(CONFIRMED)
        old = CONFIRMED[1]
        new = old.replace("peer=20", "peer=30")
        both = {"30": new, "20": old}
        self.assertEqual(usb.newly_confirmed(previous, ("10", both)), "30")
        for current in (previous, ("11", both),
                        ("10", {**both, "40": new.replace("peer=30", "peer=40")}),
                        ("10", {**both, "20": old.replace("product=2", "product=3")}),
                        ("10", {**both, "30": new.replace("confirmed", "reserved")}),
                        ("10", {**both, "30": new.replace("confirmed", "completion_pending")})):
            with self.subTest(current=current), self.assertRaises(usb.Refused):
                usb.newly_confirmed(previous, current)

    def test_reinspect_stopped_controller_without_pairing(self):
        current = usb.ledger(CONFIRMED)
        replies = [[DONE], STOPPED, ["issuer_check=passed source=stored persisted=0"],
                   CONFIRMED, [usb.QUEUED, FIRST], [ROW, END, DONE], CONFIRMED]
        with patch.object(usb, "preflight", return_value=current) as check, \
                patch.object(usb, "send", side_effect=replies) as send, \
                patch.object(usb, "submit") as submit, patch.object(usb, "restore") as restore:
            self.assertEqual(usb.reinspect(None, 7, usb.ledger(EMPTY), current), [FIRST, ROW, END])
            check.assert_called_once_with(None, 7, reviewing=True)
            self.assertEqual(send.call_args_list, [call(None, cmd) for cmd in (
                "fabric-operation-status", "matter-status", "fabric-check", "fabric-peers",
                "fabric-inspect 20", "fabric-operation-status", "fabric-peers")])
            submit.assert_not_called()
            restore.assert_called_once_with(None, 7)

    def test_reinspect_leaves_running_worker_alone(self):
        current = usb.ledger(CONFIRMED)
        with patch.object(usb, "preflight", return_value=current), \
                patch.object(usb, "send", return_value=[DONE.replace("succeeded", "running")]) as send, \
                patch.object(usb, "pause") as pause, patch.object(usb, "restore") as restore:
            with self.assertRaises(usb.Refused):
                usb.reinspect(None, 7, usb.ledger(EMPTY), current)
            send.assert_called_once_with(None, "fabric-operation-status")
            pause.assert_not_called()
            restore.assert_not_called()

    def test_reinspect_restores_after_incomplete_inventory_or_ledger_change(self):
        current = usb.ledger(CONFIRMED)
        for inventory, final in (([ROW, DONE], CONFIRMED), ([ROW, END, DONE], EMPTY)):
            replies = [[DONE], ACTIVE, CONFIRMED, [usb.QUEUED, FIRST], inventory, final]
            with self.subTest(inventory=inventory), patch.object(usb, "preflight", return_value=current), \
                    patch.object(usb, "send", side_effect=replies), patch.object(usb, "pause") as pause, \
                    patch.object(usb, "submit") as submit, patch.object(usb, "restore") as restore:
                with self.assertRaises(usb.Refused):
                    usb.reinspect(None, 7, usb.ledger(EMPTY), current)
                pause.assert_called_once_with(None, 7, current)
                submit.assert_not_called()
                restore.assert_called_once_with(None, 7)

    @patch.object(usb.time,"sleep")
    def test_multi_peer_restore_waits_for_every_enabled_slot_and_wheel(self,_):
        topology={"lamps":[{"peer":{"type":"matter"}},{"peer":{"type":"tradfri"},"enabled":False},
                           {"peer":{"type":"tradfri"}}],"wheels":[{"node":"21"},{"node":"22"}]}
        cfg=["config revision=7",json.dumps(topology)]
        expected="Managed fresh lamp mask=0x0005 subscribed wheel mask=0x03"
        self.assertEqual(usb.expected_health(cfg,7),(expected,True))
        with patch.object(usb,"send",side_effect=[cfg,ACTIVE,ACTIVE[:1]+[expected]]) as send:
            usb.restore(None,7)
            self.assertEqual(send.call_count,3)

    def test_revision_before_stop(self):
        with patch.object(usb,"send",return_value=["config revision=8"]) as send:
            with self.assertRaises(usb.Refused):
                usb.preflight(None,7)
            send.assert_called_once_with(None,"config-show")

    @patch.object(usb.time,"sleep")
    def test_resume_only_when_idle(self, sleep):
        with patch.object(usb,"send",side_effect=[["config revision=7",'{"lamps":[{"peer":{"type":"matter"}}],"wheels":[]}'],ACTIVE[:1],STOPPED,["config revision=7"],
                ["Saved controller starting (matching Wi-Fi and revision)."],ACTIVE]) as send:
            usb.restore(None,7)
            self.assertEqual(send.call_args_list.count(call(None,"boot-start 7")),1)
        with patch.object(usb,"send",side_effect=[["config revision=8"]]) as send:
            with self.assertRaises(usb.Refused):
                usb.restore(None,7)
            self.assertEqual(send.call_count,1)

    @patch.object(usb.time,"sleep")
    def test_restore_even_on_issuer_change(self, sleep):
        with patch.object(usb,"send",side_effect=[
                ["Matter route stop requested; wait for stopped status."], STOPPED,CONFIRMED]), \
                patch.object(usb,"restore") as restore, patch.object(usb,"submit") as submit:
            with self.assertRaises(usb.Refused):
                usb.pair(None,7,("10",{}),None)
            restore.assert_called_once_with(None,7)
            submit.assert_not_called()

    @patch.object(usb.time,"sleep")
    def test_success_and_ambiguous_result(self, sleep):
        for state in ("confirmed","completion_pending","reserved"):
            replies=[["Matter route stop requested; wait for stopped status."], STOPPED, EMPTY,
                     ["config revision=7"],["issuer_check=passed source=stored persisted=0"],
                     ["Commissioning UTC established for this boot for 20 minutes. Verify this was the correct time."],
                     [f"commission_trusted_utc={int(usb.time.time())}"],
                     [DONE.replace("mode=3","mode=0")],
                     [CONFIRMED[0], CONFIRMED[1].replace("confirmed",state)]]
            with patch.object(usb,"send",side_effect=replies),patch.object(usb,"restore") as resume, \
                    patch.object(usb,"submit"),patch.object(usb,"inspect") as inspect:
                if state=="confirmed":
                    usb.pair(None,7,("10",{}),None)
                    inspect.assert_called_once_with(None,"10","20")
                else:
                    with self.assertRaises(usb.Refused):
                        usb.pair(None,7,("10",{}),None)
                    inspect.assert_not_called()
                resume.assert_called_once_with(None,7)

    def test_no_submission_at_ordinary_prompt(self):
        class Port:
            in_waiting=100
            def __init__(self):self.writes=[]
            def write(self, data):self.writes.append(data)
            def read(self, n):return usb.PROMPT
        port=Port()
        with self.assertRaises(usb.Refused):
            usb.submit(port,None)
        self.assertEqual(port.writes,[b"fabric-pair\r",b"\x03"])
