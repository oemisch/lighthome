"""Verify the actual Bonjour advertisement without printing HomeKit identifiers."""
import os
import pty
import re
import select
import subprocess
import sys
import time


def discover(timeout=15):
    master, slave = pty.openpty()
    try:
        with subprocess.Popen(
            ["/usr/bin/dns-sd", "-L", "LightHome", "_hap._tcp", "local."],
            stdout=slave, stderr=slave
        ) as process:
            try:
                deadline = time.monotonic() + timeout
                data = b""
                while time.monotonic() < deadline and process.poll() is None:
                    if not select.select([master], [], [], 0.3)[0]:
                        continue
                    data = (data + os.read(master, 4096))[-16384:]
                    if (re.search(rb"lighthome-[0-9a-f]{6}\.local\.:51826\b", data, re.I)
                            and re.search(rb"\bci=2\b", data)
                            and re.search(rb"\bsf=1\b", data)):
                        return True
                return False
            finally:
                if process.poll() is None:
                    process.terminate()
    finally:
        os.close(master)
        os.close(slave)


if __name__ == "__main__":
    sys.exit(0 if discover() else 1)
