"""Run one booted simulator against disposable, process-isolated TLS workers."""
from pathlib import Path
import argparse
import os
import subprocess
import sys

parser = argparse.ArgumentParser()
parser.add_argument("simulator")
parser.add_argument("--reuse", action="store_true", help="Reuse an already tested iOS build")
args = parser.parse_args()
root = Path(__file__).resolve().parents[3]
sim = ["xcrun", "simctl", "spawn", args.simulator, "launchctl"]
name = "LH_HUB_TEST_PORT"
fixture = subprocess.Popen([sys.executable, "-u", str(Path(__file__).with_name("hub_fixture.py"))],
                           text=True, stdout=subprocess.PIPE)
try:
    port = int(fixture.stdout.readline())
    subprocess.run(sim + ["setenv", name, str(port)], check=True)
    cmd = ["xcodebuild", "-project", "ios/LightHome.xcodeproj", "-scheme", "LightHome",
           "-derivedDataPath", "ios/.build/DerivedData",
           "-clonedSourcePackagesDirPath", "ios/.build/SourcePackages",
           "-disableAutomaticPackageResolution", "-jobs", "2", "-destination", "id="+args.simulator,
           "-parallel-testing-enabled", "NO", "-collect-test-diagnostics", "never",
           "test-without-building" if args.reuse else "test"]
    success = False
    with subprocess.Popen(cmd, cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as tests:
        for line in tests.stdout:
            if "testHubLoopback" in line and "passed (" in line:
                success = True
            if any(word in line for word in ("Executed ", "testHubLoopback", "error:", "** TEST")):
                print(line.strip()[:220])
        if tests.wait() != 0 or not success:
            raise RuntimeError("The simulator integration test failed or was skipped")
    if fixture.wait(timeout=45) != 0:
        raise RuntimeError("Hub fixture failed")
finally:
    subprocess.run(sim + ["unsetenv", name], check=False)
    if fixture.poll() is None:
        fixture.terminate()
        fixture.wait(timeout=15)
    print(fixture.stdout.read(), end="")
