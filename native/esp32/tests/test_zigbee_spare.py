"""Simulated firmware responses, never a real admission window."""
import importlib.util
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

root=Path(__file__).parents[1]
sys.path.insert(0,str(root))
spec=importlib.util.spec_from_file_location("spare",root/"zigbee-spare.py")
spare=importlib.util.module_from_spec(spec)
spec.loader.exec_module(spare)
NETWORK=("0102030405060708","1112131415161718")
DEVICE=("0x1234","2122232425262728")
ONE="join_result=one short=0x1234 ieee="+DEVICE[1]


class Port:
    def __init__(self, replies):
        self.replies=iter(replies)
        self.writes=[]
        self.data=b""

    def write(self, command):
        self.writes.append(command)
        reply=next(self.replies).encode()+b"\r\n"
        self.data+=reply if spare.PROMPT in reply else reply+spare.PROMPT

    @property
    def in_waiting(self):
        return min(5,len(self.data))

    def read(self,n):
        data,self.data=self.data[:n],self.data[n:]
        return data


class TestSpare(unittest.TestCase):
    def responses(self,profile="rgb"):
        return [
            "Zigbee active endpoints: ieee="+DEVICE[1]+" 1 2",
            "Zigbee endpoint: ieee="+DEVICE[1]+" endpoint=1 onOff=0 level=0 colorCluster=0",
            "Zigbee endpoint: ieee="+DEVICE[1]+" endpoint=2 onOff=1 level=1 colorCluster=1",
            f"Zigbee probe: coordinator={NETWORK[0]} pan={NETWORK[1]} ieee={DEVICE[1]} endpoint=2 profile={profile} verified=1",
            f"Zigbee network: coordinator={NETWORK[0]} pan={NETWORK[1]}",ONE]

    def test_async_and_verified_profiles(self):
        for profile in ("rgb","white","level","outlet"):
            replies=self.responses(profile)
            if profile=="white":
                replies.insert(3,spare.FAILED)
            if profile in ("level","outlet"):
                replies[2]=replies[2].replace("colorCluster=1","colorCluster=0")
            if profile=="outlet":
                replies[2]=replies[2].replace("level=1","level=0")
            replies[0]="request sent\r\nlighthome> "+replies[0]
            port=Port(replies)
            lamp=spare.inspect(port,NETWORK,DEVICE)
            self.assertEqual((lamp["endpoint"],lamp["profile"],lamp["peer"]["ieee"]),(2,profile,DEVICE[1]))
            self.assertTrue(all(c.split()[0] in (b"zigbee-endpoints",b"zigbee-inspect",b"zigbee-probe",
                                b"zigbee-network-identity",b"zigbee-join-result") for c in port.writes))

    def test_identity_change_and_ambiguity(self):
        for index,old,new in [(0,"1 2","1 1"),(1,"onOff=0","onOff=1"),(3,DEVICE[1],NETWORK[0]),
                              (4,NETWORK[1],NETWORK[0]),(5,DEVICE[0],"0x3344")]:
            replies=self.responses()
            replies[index]=replies[index].replace(old,new)
            with self.assertRaises(spare.Refused):
                spare.inspect(Port(replies),NETWORK,DEVICE)

    def test_no_downgrade_on_incomplete_color(self):
        replies=self.responses()[:3]+[spare.FAILED]*2
        with self.assertRaises(spare.Refused):
            spare.inspect(Port(replies),NETWORK,DEVICE)

    @patch.object(spare.time,"sleep",return_value=None)
    def test_close_when_ambiguous(self,_):
        p=Port(["60-second lab join window: ESP_OK","join_result=ambiguous","close join window: ESP_OK"])
        with self.assertRaises(spare.Refused):
            spare.admit(p)
        self.assertEqual(p.writes[-1],b"zigbee-close\r")

    def test_preserve_existing_config_and_plan(self):
        for responses in [["config revision=1"],["config revision=0","config_plan=staged base=0"]]:
            p=Port(responses)
            with self.assertRaises(spare.Refused):
                spare.baseline(p,"desk",0)
            self.assertNotIn(b"config-plan\r",p.writes)

    def test_existing_topology_is_protected(self):
        import hashlib
        import json
        old={"lamps":[{"id":"old","enabled":False}],"wheels":[{"id":"wheel"}],"colorProfile":{"gamma":1.7}}
        base=spare.baseline(Port(["config revision=7\r\n"+json.dumps(old),"config_plan=none"]),"desk",7)
        lamp={"peer":{"type":"zigbee","ieee":DEVICE[1]},"endpoint":1,"profile":"white"}
        raw=json.dumps({**old,"lamps":old["lamps"]+[{"id":"desk",**lamp}]})
        digest=hashlib.sha256(raw.encode()).hexdigest()
        lines=["config plan base=7 changed=1 lamps=2 wheels=1 diff.colorProfile=0",
               'effective.colorProfile={"warmKelvin":null,"brightKelvin":3000,"gamma":1.7,"rgbSplit":0.4,"rgb":[]}',
               "Candidate topology to be applied:",raw,"plan.sha256="+digest]
        self.assertEqual(spare.verify_append(lines,base,7,"desk",lamp)[2],digest)
        for bad in [{**base,"wheels":[]},{**base,"colorProfile":{}},{**base,"lamps":[]}]:
            with self.assertRaises(spare.Refused):
                spare.verify_append(lines,bad,7,"desk",lamp)
        with self.assertRaises(spare.Refused):
            spare.verify_append(lines,base,8,"desk",lamp)
        with self.assertRaises(spare.Refused):
            spare.baseline(Port(["config revision=7\r\n"+json.dumps(old)]),"old",7)


class RunningControllerTest(unittest.TestCase):
    def setUp(self):
        from types import SimpleNamespace
        self.args = SimpleNamespace(expected_revision=7,check_only=False,
                                    join_spare=False,stage_role=None)
        self.before = (("10",{}),"20")

    def test_running_check_does_not_stop_or_open_network(self):
        self.args.check_only=True
        with patch.object(spare,"running_controller",return_value=self.before), \
             patch.object(spare,"admit") as admit, patch.object(spare,"last") as last, \
             patch.dict(spare.USB,{"pause":self.fail}):
            spare.inspect_running(None,self.args)
            admit.assert_not_called()
            last.assert_not_called()

    def test_no_device_or_changed_controller_keeps_worker_running(self):
        for device,new in [(None,self.before),(DEVICE,(("10",{}),"30"))]:
            with patch.object(spare,"running_controller",side_effect=[self.before,new]), \
                 patch.object(spare,"last",return_value=device), \
                 patch.dict(spare.USB,{"pause":self.fail}), self.assertRaises(spare.Refused):
                spare.inspect_running(None,self.args)

    def test_refuse_active_trial_and_missing_subscription(self):
        for state in ["wheel_trial_position=3 remaining_ms=1000\r\npassive_wheel_live=1 passive_events=1",
                      "wheel_trial_position=0 remaining_ms=0\r\npassive_wheel_live=0 passive_events=0"]:
            port=Port(["boot_passive_node=20",state])
            with patch.dict(spare.USB,{"preflight":lambda *_:self.before[0]}), \
                 self.assertRaises(spare.USB["Refused"]):
                spare.running_controller(port,7)
            self.assertEqual(port.writes,[b"boot-status\r",b"matter-status\r"])

    def test_pause_follows_admission_and_resumes_on_all_exits(self):
        self.args.join_spare=True
        for outcome in ("success","interrupt","probe","pause","ambiguous"):
            trace=[]
            def admit(port):
                trace.append("closed")
                return DEVICE
            def pause(*args):
                trace.append("pause")
                if outcome=="pause":raise spare.USB["Refused"]()
            def inspect(*args):
                trace.append("inspect")
                if outcome=="interrupt":raise KeyboardInterrupt
                if outcome=="probe":raise spare.Refused()
                return {"endpoint":2,"profile":"rgb"}
            def restore(*args):
                self.assertEqual(args,(None,7,self.before))
                trace.append("restore")
            with patch.object(spare,"running_controller",return_value=self.before), \
                 patch.object(spare,"admit",side_effect=admit),patch.dict(spare.USB,{"pause":pause}), \
                 patch.object(spare,"last",return_value=None if outcome=="ambiguous" else DEVICE), \
                 patch.object(spare,"inspect",side_effect=inspect), \
                 patch.object(spare,"preflight",return_value=NETWORK), \
                 patch.object(spare,"restore_controller",side_effect=restore):
                if outcome=="success":
                    spare.inspect_running(None,self.args)
                else:
                    with self.assertRaises((KeyboardInterrupt,spare.Refused,spare.USB["Refused"])):
                        spare.inspect_running(None,self.args)
            self.assertEqual(trace[:2],["closed","pause"])
            self.assertEqual(trace[-1],"restore")

    @patch.object(spare.time,"sleep",return_value=None)
    def test_checks_fresh_and_passive_after_restore(self,_):
        p=Port(["config revision=7","boot_passive_node=20",
                "owned local_node=10 reservations=0/64","passive_wheel_live=0 passive_events=0",
                "passive_wheel_live=1 passive_events=0\r\nManaged fresh lamp mask=0x0001 subscribed wheel mask=0x00"])
        with patch.dict(spare.USB,{"restore":lambda *_:None}):
            spare.restore_controller(p,7,self.before)
        self.assertEqual(p.writes.count(b"matter-status\r"),2)

    def test_restore_refuses_unrelated_boot(self):
        for replies in [["config revision=8"],["config revision=7","boot_passive_node=30"]]:
            p=Port(replies)
            with patch.dict(spare.USB,{"restore":self.fail}),self.assertRaises(spare.Refused):
                spare.restore_controller(p,7,self.before)
