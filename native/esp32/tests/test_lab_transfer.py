"""Synthetic cases only; no serial device or real fabric."""
import importlib.util
import json
from pathlib import Path
import unittest
import sys
sys.path.insert(0,str(Path(__file__).parents[1]))

spec = importlib.util.spec_from_file_location("lab_transfer", Path(__file__).parents[1] / "lab-transfer.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class LabTransfer(unittest.TestCase):
    def test_monitor_uses_one_endpoint_without_saved_topology(self):
        self.assertEqual(module.command_for("monitor","fd00::20",5540,456,1,123,65521),
                         "matter-power fd00::20 5540 456 1 monitor 123 65521\r")

    def test_monitor_bridge_keeps_single_peer(self):
        self.assertEqual(module.command_for("monitor-bridge","fd00::20",5540,456,1,123,65521),
                         "matter-power fd00::20 5540 456 1 monitor-bridge 123 65521\r")

    def test_physical_monitor_requires_explicit_revision(self):
        args = ("fd00::20",5540,456,1,123,65521)
        self.assertEqual(module.command_for("monitor-zigbee",*args,bridge_revision=7),
                         "matter-power fd00::20 5540 456 1 monitor-zigbee 123 65521 7\r")
        for rev in (None,0,-1,2**64):
            with self.assertRaises(ValueError):
                module.command_for("monitor-zigbee",*args,bridge_revision=rev)
        with self.assertRaises(ValueError):
            module.command_for("monitor-bridge",*args,bridge_revision=1)
        with self.assertRaises(ValueError):
            module.command_for("monitor-zigbee",*args,target=" extra",bridge_revision=1)

    def make_export(self):
        return {
            "localNodeId": "123", "vendorId": 65521, "peers": {"bench": "456"},
            "privateKey": "12" * 32, "identityProtectionKey": "ab" * 16,
            "rootCert": "34", "operationalCert": "56",
        }

    def test_valid_export_and_optional_icac(self):
        node, peer, vendor, fields = module.parse_export(json.dumps(self.make_export()), "bench")
        self.assertEqual((node, peer, vendor), (123, 456, 65521))
        self.assertEqual(list(map(len, fields)), [64, 32, 2, 2, 0])

    def test_rejects_malformed_secret_or_cert(self):
        for key, value in [("privateKey", "a" * 63), ("identityProtectionKey", "zz" * 16),
                           ("rootCert", ""), ("operationalCert", "ab" * 401),
                           ("intermediateCert", "x1")]:
            with self.subTest(key=key):
                export = self.make_export()
                export[key] = value
                with self.assertRaises(ValueError):
                    module.parse_export(json.dumps(export), "bench")

    def test_rejects_invalid_peer(self):
        for peer in ("0", "123", "18446744073709551615"):
            export = self.make_export()
            export["peers"]["bench"] = peer
            with self.assertRaises(ValueError):
                module.parse_export(json.dumps(export), "bench")
        with self.assertRaises(KeyError):
            module.parse_export(json.dumps(self.make_export()), "missing")

    def test_boot_plan_public_command_and_exact_revision(self):
        self.assertEqual(module.command_for("boot-plan","fd00::20",5540,456,7,123,65521),"boot-plan 7 123 65521\r")
        self.assertEqual(module.command_for("managed","fd00::20",5540,456,7,123,65521),"matter-run 7 123 65521\r")
        line="boot plan revision=7 zigbee_resume=1 credentials=validated plan_id=" + "a"*64 + "; apply explicitly (no restart)"
        self.assertEqual(module.matching_boot_plan(line,7),"a"*64)
        self.assertIsNone(module.matching_boot_plan(line.replace("a"*64,"a"*63),7))
        self.assertFalse(module.matching_boot_plan(line,8))
        self.assertFalse(module.matching_boot_plan(line+" unexpected",7))

    def test_route_target_mappings(self):
        export=self.make_export()
        export["peers"]["lamp"]="789"
        raw=json.dumps(export)
        self.assertEqual(module.route_target(raw,456,3,None,None,5540,None,None,"white"),"")
        self.assertEqual(module.route_target(raw,456,3,"lamp","fd00::4",5540,1,3,"white"),
                         " fd00::4 5540 789 1 3 white")
        self.assertEqual(module.route_target(raw,456,0,"lamp","fd00::4",5540,1,1,"level"),
                         " fd00::4 5540 789 1 1 level")
        for mask,role,address,position in [(0,None,None,None),(8,None,None,None),
                (3,"lamp","fd00::4",2),(1,"bench","fd00::4",2),
                (1,"lamp","ff02::1",2)]:
            with self.subTest(mask=mask,role=role,position=position):
                with self.assertRaises(ValueError):
                    module.route_target(raw,456,mask,role,address,5540,1 if role else None,position,"white")


if __name__ == "__main__":
    unittest.main()
