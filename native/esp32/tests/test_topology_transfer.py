"""Synthetic topology transport/plan validation; no real serial device."""
import importlib.util
import hashlib
import pathlib
import unittest
import sys
sys.path.insert(0,str(pathlib.Path(__file__).parents[1]))

spec = importlib.util.spec_from_file_location("topology_transfer", pathlib.Path(__file__).parents[1] / "topology-transfer.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class TopologyTransfer(unittest.TestCase):
    def test_compact_and_bound(self):
        raw = b'{ "lamps": [], "wheels": [] }'
        self.assertEqual(module.pack(raw), b'{"lamps":[],"wheels":[]}')
        for bad in (b'{"lamps":[],"lamps":[]}', b'{"x":NaN}', b'[]', b'{"x":"' + b'a'*8192 + b'"}'):
            with self.assertRaises(ValueError):
                module.pack(bad)

    def test_exact_echo_and_revision(self):
        candidate = b'{"lamps":[],"wheels":[]}'
        lines = [
            "config plan base=17 changed=1 lamps=0 wheels=0 diff.colorProfile=0",
            'effective.colorProfile={"warmKelvin":null,"brightKelvin":3000,"gamma":1.2,"rgbSplit":0.4,"rgb":[[255,104,18],[255,152,57],[255,180,119]]}',
            "Candidate topology to be applied:",
            candidate.decode(),
            f"plan.sha256={hashlib.sha256(candidate).hexdigest()}",
            "lighthome> ",
        ]
        revision, changed, _, _, digest = module.verify_plan(lines, candidate)
        self.assertEqual(revision, 17)
        self.assertTrue(changed)
        self.assertEqual(digest, hashlib.sha256(candidate).hexdigest())
        for wrong in (b'{"lamps":[]}', b'{}'):
            with self.assertRaises(ValueError):
                module.verify_plan(lines, wrong)
        lines[4] = "plan.sha256=" + "0"*64
        with self.assertRaises(ValueError):
            module.verify_plan(lines, candidate)


if __name__ == "__main__":
    unittest.main()
