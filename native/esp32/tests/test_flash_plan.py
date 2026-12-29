"""Synthetic offline flash-plan guard tests; no serial device."""
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("flash_plan", Path(__file__).parents[1] / "verify-flash-plan.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


def table(entries):
    body = b"".join(struct.pack("<2sBBLL16sL", b"\xaa\x50", kind, subtype, offset, size,
                                name.encode("ascii"), flags)
                    for name, (kind, subtype, offset, size, flags) in entries.items())
    body += module.MD5_MARKER + hashlib.md5(body).digest()
    return body.ljust(0xc00, b"\xff")


class FlashPlan(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.build = Path(self.temp.name)
        files = {hex(offset): name for offset, (name, _) in module.FILES.items()}
        self.manifest = {
            "extra_esptool_args": {"after": "hard_reset", "before": "default_reset", "stub": False, "chip": "esp32c5"},
            "flash_settings": {k[2:]: v for k, v in module.OPTIONS.items()},
            "write_flash_args": [item for pair in module.OPTIONS.items() for item in pair],
            "flash_files": files,
        }
        for key, offset in (("bootloader", 0x2000), ("partition-table", 0x8000), ("app", 0x40000)):
            self.manifest[key] = {"offset": hex(offset), "file": files[hex(offset)], "encrypted": "false"}
        self.write_manifest()
        self.args = " ".join(self.manifest["write_flash_args"] + [item for pair in files.items() for item in pair])
        (self.build / "flash_args").write_text(self.args)
        for offset, (name, _) in module.FILES.items():
            path = self.build / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(table(module.PARTITIONS) if offset == 0x8000 else b"\xe9" + bytes(11) + b"\x17\0" + bytes(10))

    def write_manifest(self):
        (self.build / "flasher_args.json").write_text(json.dumps(self.manifest))

    def prepare_ota(self):
        self.manifest["flash_files"]["0x660000"] = "ota_data_initial.bin"
        self.manifest["otadata"] = {"offset": "0x660000", "file": "ota_data_initial.bin", "encrypted": "false"}
        self.write_manifest()
        (self.build / "flash_args").write_text(self.args + " 0x660000 ota_data_initial.bin")
        (self.build / "ota_data_initial.bin").write_bytes(b"\xff" * 8192)
        (self.build / "partition_table/partition-table.bin").write_bytes(table(module.OTA_PARTITIONS))
        for directory in (self.build, self.build / "bootloader"):
            (directory / "config").mkdir()
            (directory / "config/sdkconfig.json").write_text(json.dumps({
                "BOOTLOADER_APP_ROLLBACK_ENABLE": True,
                "PARTITION_TABLE_FILENAME": "partitions-ota.csv",
            }))

    def test_explicit_ota_bootstrap_only(self):
        self.prepare_ota()
        self.assertEqual([x[0] for x in module.verify_plan(self.build, ota=True)],
                         [0x2000, 0x8000, 0x40000, 0x660000])
        with self.assertRaisesRegex(ValueError, "unexpected flash files"):
            module.verify_plan(self.build)
        with self.assertRaisesRegex(ValueError, "layout changed"):
            module.verify_partition_table(table(module.PARTITIONS), ota=True)

    def test_ota_requires_rollback_bootloader_and_app(self):
        self.prepare_ota()
        for directory in (self.build, self.build / "bootloader"):
            path = directory / "config/sdkconfig.json"
            original = json.loads(path.read_text())
            for key, value in [("BOOTLOADER_APP_ROLLBACK_ENABLE", False), ("BOOTLOADER_APP_ANTI_ROLLBACK", True)]:
                path.write_text(json.dumps({**original, key: value}))
                with self.assertRaisesRegex(ValueError, "rollback profile"):
                    module.verify_plan(self.build, ota=True)
            path.write_text(json.dumps(original))

    def test_ota_metadata_blank_exact_size(self):
        self.prepare_ota()
        for contents in (b"\xff" * 4096, bytes(8192)):
            (self.build / "ota_data_initial.bin").write_bytes(contents)
            with self.assertRaisesRegex(ValueError, "two erased sectors"):
                module.verify_plan(self.build, ota=True)

    def test_ota_must_fit_both_slots(self):
        self.prepare_ota()
        with (self.build / "lighthome_esp32.bin").open("r+b") as handle:
            handle.truncate(0x480001)
        with self.assertRaisesRegex(ValueError, "exceeds reserved region"):
            module.verify_plan(self.build, ota=True)

    def test_ota_cannot_relocate_data_or_slots(self):
        self.prepare_ota()
        for name in ("lh_config", "lh_vault", "zb_storage", "otadata", "ota_0", "ota_1"):
            changed = dict(module.OTA_PARTITIONS)
            kind, subtype, offset, size, flags = changed[name]
            changed[name] = (kind, subtype, offset + 0x10000, size, flags)
            with self.assertRaisesRegex(ValueError, "layout changed"):
                module.verify_partition_table(table(changed), ota=True)

    def test_valid_plan(self):
        result = module.verify_plan(self.build)
        self.assertEqual(len(result), 3)
        self.assertTrue(all(len(row[3]) == 64 for row in result))

    def test_persistent_region_cannot_move_even_with_valid_checksum(self):
        changed = dict(module.PARTITIONS)
        changed["lh_vault"] = (1, 2, 0x660000, 0x10000, 0)
        (self.build / "partition_table/partition-table.bin").write_bytes(table(changed))
        with self.assertRaisesRegex(ValueError, "layout changed"):
            module.verify_plan(self.build)

    def test_rejects_old_zigbee_factory_subtype(self):
        changed = dict(module.PARTITIONS, zb_fct=(1, 0x80, 0x30000, 0x1000, 0))
        (self.build / "partition_table/partition-table.bin").write_bytes(table(changed))
        with self.assertRaisesRegex(ValueError, "layout changed"):
            module.verify_plan(self.build)

    def test_bad_checksum(self):
        bad = bytearray(table(module.PARTITIONS))
        bad[16] ^= 1
        (self.build / "partition_table/partition-table.bin").write_bytes(bad)
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            module.verify_plan(self.build)

    def test_no_extra_flash_files_or_flags(self):
        (self.build / "flash_args").write_text(self.args + " 0x650000 vault.bin")
        with self.assertRaises(ValueError):
            module.verify_plan(self.build)
        (self.build / "flash_args").write_text(self.args + " --erase-all yes")
        with self.assertRaises(ValueError):
            module.verify_plan(self.build)
        (self.build / "flash_args").write_text(self.args)
        self.manifest["flash_files"]["0x650000"] = "vault.bin"
        self.write_manifest()
        with self.assertRaises(ValueError):
            module.verify_plan(self.build)

    def test_wrong_chip_or_out_of_bounds_image(self):
        path = self.build / "lighthome_esp32.bin"
        data = bytearray(path.read_bytes())
        data[12] = 0
        path.write_bytes(data)
        with self.assertRaisesRegex(ValueError, "wrong image header"):
            module.verify_plan(self.build)
        with path.open("wb") as handle:
            handle.truncate(0x600001)
        with self.assertRaisesRegex(ValueError, "exceeds reserved region"):
            module.verify_plan(self.build)


if __name__ == "__main__":
    unittest.main()
