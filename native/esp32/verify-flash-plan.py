#!/usr/bin/env python3
"""Offline guard for the current C5 bench flash layout. Never opens a device.

This guards persistent partition offsets and the generated flash file list;
image hashes identify the reviewed artifacts, not firmware authenticity.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import struct
import sys

# Existing storage offsets are intentionally pinned independently of the CSV.
# A layout change requires an explicit migration review, not a verifier update
# to make an unexpected build pass.
PARTITIONS = {
    "nvs": (1, 2, 0x9000, 0x6000, 0),
    "phy_init": (1, 1, 0xf000, 0x1000, 0),
    # Zigbee SDK 1.x looks up both partitions with DATA_FAT (0x81).
    "zb_storage": (1, 0x81, 0x10000, 0x20000, 0),
    "zb_fct": (1, 0x81, 0x30000, 0x1000, 0),
    "factory": (0, 0, 0x40000, 0x600000, 0),
    "lh_config": (1, 2, 0x640000, 0x10000, 0),
    "lh_vault": (1, 2, 0x650000, 0x10000, 0),
}
FILES = {
    0x2000: ("bootloader/bootloader.bin", 0x6000),
    0x8000: ("partition_table/partition-table.bin", 0x1000),
    0x40000: ("lighthome_esp32.bin", 0x600000),
}
OTA_PARTITIONS = {
    **PARTITIONS,
    "otadata": (1, 0, 0x660000, 0x2000, 0),
    "ota_0": (0, 0x10, 0x670000, 0x480000, 0),
    "ota_1": (0, 0x11, 0xaf0000, 0x480000, 0),
}
OTA_FILES = {
    **FILES,
    # The factory binary must also fit in either update slot.
    0x40000: ("lighthome_esp32.bin", 0x480000),
    0x660000: ("ota_data_initial.bin", 0x2000),
}
OPTIONS = {"--flash_mode": "dio", "--flash_freq": "80m", "--flash_size": "16MB"}
MD5_MARKER = b"\xeb\xeb" + b"\xff" * 14


def require(condition, message):
    if not condition:
        raise ValueError(message)


def pairs(items):
    result = {}
    for key, value in items:
        require(key not in result, "duplicate JSON key")
        result[key] = value
    return result


def verify_partition_table(data, *, ota=False):
    require(len(data) == 0xc00, "unexpected partition table length")
    entries = {}
    for offset in range(0, len(data), 32):
        entry = data[offset:offset+32]
        if entry.startswith(MD5_MARKER):
            require(entry[16:] == hashlib.md5(data[:offset]).digest(), "partition checksum mismatch")
            require(data[offset+32:] == b"\xff" * (len(data)-offset-32), "unexpected partition table suffix")
            require(entries == (OTA_PARTITIONS if ota else PARTITIONS), "persistent partition layout changed")
            return
        magic, kind, subtype, start, size, label, flags = struct.unpack("<2sBBLL16sL", entry)
        require(magic == b"\xaa\x50", "invalid partition entry or missing checksum")
        name = label.rstrip(b"\0").decode("ascii")
        require(name not in entries, "duplicate partition")
        entries[name] = (kind, subtype, start, size, flags)
    raise ValueError("missing partition checksum")


def parse_args(tokens, with_files):
    require(len(tokens) % 2 == 0, "unexpected flash arguments")
    options, files = {}, {}
    for key, value in zip(tokens[::2], tokens[1::2]):
        if key in OPTIONS:
            require(key not in options, "duplicate flash option")
            options[key] = value
        else:
            require(with_files and key.startswith("0x"), "unsupported flash option")
            offset = int(key, 16)
            require(offset not in files, "duplicate flash offset")
            files[offset] = value
    require(options == OPTIONS, "unexpected flash settings")
    return files


def verify_plan(build, *, ota=False):
    files = OTA_FILES if ota else FILES
    expected = {offset: name for offset, (name, _) in files.items()}
    if ota:
        for directory in (build, build / "bootloader"):
            config = json.loads((directory / "config/sdkconfig.json").read_text(), object_pairs_hook=pairs)
            require(config.get("BOOTLOADER_APP_ROLLBACK_ENABLE") is True
                    and not config.get("BOOTLOADER_APP_ANTI_ROLLBACK")
                    and config.get("PARTITION_TABLE_FILENAME") == "partitions-ota.csv",
                    "OTA requires the rollback profile for both app and bootloader")
    manifest = json.loads((build / "flasher_args.json").read_text(), object_pairs_hook=pairs)
    require(manifest["extra_esptool_args"] == {
        "after": "hard_reset", "before": "default_reset", "stub": False, "chip": "esp32c5"
    }, "unexpected target/reset options")
    require(manifest["flash_settings"] == {k[2:]: v for k, v in OPTIONS.items()}, "unexpected flash settings")
    require(parse_args(manifest["write_flash_args"], False) == {}, "unexpected write flags")
    raw_files = manifest["flash_files"]
    require(len(raw_files) == len(expected), "unexpected flash files")
    require({int(k, 16): v for k, v in raw_files.items()} == expected, "unexpected flash files")
    require(parse_args(shlex.split((build / "flash_args").read_text()), True) == expected, "flash_args differs from expected plan")
    images = [("bootloader", 0x2000), ("partition-table", 0x8000), ("app", 0x40000)]
    if ota:
        images.append(("otadata", 0x660000))
    for key, offset in images:
        require(manifest[key] == {"offset": hex(offset), "file": expected[offset], "encrypted": "false"}, "unexpected image metadata")
    result = []
    for offset, (name, capacity) in files.items():
        path = build / name
        size = path.stat().st_size
        require(0 < size <= capacity, "image exceeds reserved region or is empty")
        data = path.read_bytes()
        require(len(data) == size, "image changed during verification")
        if offset == 0x8000:
            verify_partition_table(data, ota=ota)
        elif offset == 0x660000:
            require(data == b"\xff" * capacity, "OTA metadata must be exactly two erased sectors")
        else:
            # ESP-IDF image header and C5 IMAGE_CHIP_ID (23), not a full
            # image signature check; use SDK tooling for image validation.
            require(len(data) >= 24 and data[0] == 0xe9 and data[12:14] == b"\x17\0", "wrong image header/target")
        result.append((offset, name, size, hashlib.sha256(data).hexdigest()))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="generated ESP-IDF build directory")
    parser.add_argument("--ota", action="store_true", help="check the one-time OTA bootstrap layout")
    args = parser.parse_args()
    try:
        result = verify_plan(args.build, ota=args.ota)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"Flash plan rejected: {error}", file=sys.stderr)
        return 1
    for offset, name, size, digest in result:
        print(f"{offset:#08x} {name} {size} bytes sha256={digest}")
    if args.ota:
        print("Offline C5 OTA bootstrap plan verified. Includes blank OTA metadata. Never replay on an active OTA board.")
    else:
        print("Offline C5 flash plan verified; no persistent region is in the write list. No device accessed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
