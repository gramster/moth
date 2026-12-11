#!/usr/bin/env python3
"""Prove failed SEMC setup stops before startup accesses external RAM."""
import argparse
import json
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "sdk" / "tools"))
from check_board_probes import reply


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    cmd = [str(args.qemu.resolve()), "-M", "play-rt", "-display", "none",
           "-serial", "none", "-monitor", "none", "-qmp", "stdio",
           "-kernel", str(args.image.resolve())]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)
    try:
        if "QMP" not in json.loads(proc.stdout.readline()):
            raise RuntimeError("no QMP greeting")
        reply(proc, {"execute": "qmp_capabilities"})
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            result = reply(proc, {"execute": "human-monitor-command",
                                  "arguments": {"command-line":
                                                "xp /13wx 0x20000000"}})
            words = [int(s, 16) for s in
                     re.findall(r"0x[0-9a-fA-F]{8}", result)]
            if len(words) >= 13 and words[12] == 0x53454d01:
                if words[0] != 0 or words[9] != 0:
                    raise RuntimeError("main or HAL ran after failed SEMC init")
                print("play-rt: failed SEMC init stopped startup before HAL/main")
                return
            time.sleep(0.05)
        raise RuntimeError("failed SEMC init was not recorded in DTCM")
    finally:
        proc.terminate()
        proc.wait(timeout=3)
        proc.stdin.close()
        proc.stdout.close()
        proc.stderr.close()


if __name__ == "__main__":
    main()
