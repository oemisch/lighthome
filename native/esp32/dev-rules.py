"""Run from the repo root. Host-only Rust tests, including synthetic wheel events."""
import argparse
import os
from pathlib import Path
import subprocess
import time

rules = Path("native/esp32/rules")
tools = Path("target/esp32-toolchain").resolve()


def inputs():
    files = [Path("Cargo.toml"), Path("Cargo.lock"), rules / "Cargo.toml",
             rules / "Cargo.lock", Path("native/src/wheel.rs"),
             Path("native/tradfri/src/codec.rs")]
    for directory in (Path("src"), rules / "src"):
        files.extend(directory.rglob("*.rs"))
    return {p: p.stat().st_mtime_ns if p.exists() else None for p in files}


def run():
    env = os.environ.copy()
    if (tools / "cargo/bin/cargo").is_file():
        env.update(CARGO_HOME=str(tools / "cargo"), RUSTUP_HOME=str(tools / "rustup"),
                   PATH=str(tools / "cargo/bin") + os.pathsep + env["PATH"])
    start = time.monotonic()
    result = subprocess.run(["cargo", "test", "--offline", "--locked", "--lib",
                             "--manifest-path", str(rules / "Cargo.toml"),
                             "--target-dir", "native/esp32/build/dev-rules",
                             "--", "--quiet"], env=env)
    print(f"Host Rust tests: {time.monotonic()-start:.3f}s, exit {result.returncode}", flush=True)
    return result.returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--watch", action="store_true", help="rerun after Rust edits")
    args = parser.parse_args()
    if not (rules / "Cargo.toml").is_file():
        parser.error("Run from the LightHome repository root")
    previous = None
    while True:
        try:
            current = inputs()
        except FileNotFoundError:  # atomic editor save
            time.sleep(0.15)
            continue
        if current != previous:
            previous = current
            status = run()
            if not args.watch:
                return status
        time.sleep(0.25)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        raise SystemExit(130)
