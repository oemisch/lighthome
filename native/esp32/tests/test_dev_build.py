"""Exercise the local wrapper with a fake SDK and the actual flash-plan guard."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

import test_flash_plan


class DevBuild(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.app = root / "native/esp32"
        self.app.mkdir(parents=True)
        for name in ("build-local.sh", "build.sh", "verify-flash-plan.py"):
            shutil.copy(Path(__file__).parents[1] / name, self.app)
        (self.app / "dependencies.lock").touch()
        for lib, version in (("zigbee", "1.6.8"), ("zboss", "1.6.4")):
            folder = self.app / f"managed_components/espressif__esp-{lib}-lib"
            folder.mkdir(parents=True)
            (folder / "idf_component.yml").write_text(f"version: {version}\n")
        sdk = root / "target/esp32-toolchain/esp-idf"
        sdk.mkdir(parents=True)
        (sdk / "export.sh").write_text('export PATH="$tools/esp-idf:$PATH"\n')
        for path, body in (
            (sdk / "cargo", "exit 1"),
            (sdk / "idf.py", 'echo "$LIGHTHOME_HAP $*" >> calls\nexit "${BUILD_EXIT:-0}"'),
            (self.app / "prepare-homekit.sh", "touch prepared"),
        ):
            path.write_text("#!/bin/sh\n" + body + "\n")
            path.chmod(0o755)
        self.calls = self.app / "calls"

    def invoke(self, *args, failure=0):
        self.calls.write_text("")
        return subprocess.run([self.app / "build-local.sh", *args], cwd=self.app,
                              env=dict(os.environ, BUILD_EXIT=str(failure)),
                              capture_output=True, text=True)

    def test_profiles(self):
        for profile in ([], ["--ble"], ["--ota"], ["--homekit-ota"]):
            with self.subTest(profile=profile):
                plan = test_flash_plan.FlashPlan()
                plan.setUp()
                self.addCleanup(plan.doCleanups)
                if profile in (["--ota"], ["--homekit-ota"]):
                    plan.prepare_ota()
                build = self.app / ("build/firmware-ble" if profile == ["--ble"] else "build/firmware")
                if build.exists():
                    shutil.rmtree(build)
                shutil.copytree(plan.build, build)
                normal = self.invoke(*profile)
                self.assertEqual(normal.returncode, 0, normal.stderr)
                first, size = self.calls.read_text().splitlines()
                self.assertTrue(first.endswith(" build") and size.endswith(" size"))
                self.assertEqual(first.startswith("1 "), profile == ["--homekit-ota"])
                fast = self.invoke("--dev", *profile)
                self.assertEqual(fast.returncode, 0, fast.stderr)
                self.assertEqual(self.calls.read_text().splitlines(), [first])
                self.assertEqual(normal.stdout, fast.stdout)
                self.assertIn("verified", fast.stdout)
                (build / "lighthome_esp32.bin").write_bytes(b"")
                rejected = self.invoke("--dev", *profile)
                self.assertNotEqual(rejected.returncode, 0)
                self.assertIn("Flash plan rejected", rejected.stderr)
        self.assertTrue((self.app / "prepared").exists())

    def test_failures(self):
        self.assertEqual(self.invoke("--dev", "--ota", failure=9).returncode, 9)
        self.assertEqual(self.invoke("--dev", "--ota", "--ble").returncode, 2)
        self.assertEqual(self.calls.read_text(), "")


if __name__ == "__main__":
    unittest.main()
