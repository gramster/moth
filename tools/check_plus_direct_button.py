#!/usr/bin/env python3
"""Check Play+'s separate GPIO1_IO20 input through the full Moth image."""
import argparse
import json
import os
import subprocess
import time
from pathlib import Path

from check_m7_integration import memory, reply, symbol_address


def key(proc, down):
    reply(proc, {"execute": "input-send-event", "arguments": {"events": [
        {"type": "key", "data": {"down": down,
                                  "key": {"type": "qcode", "data": "f12"}}}
    ]}})


def await_count(proc, addr, count):
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        found = int.from_bytes(memory(proc, addr, 4), "little")
        if found == count:
            return
        time.sleep(.05)
    raise RuntimeError(f"Play+ direct input edge count {found}, expected {count}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--nm", type=Path, required=True)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--sd-card", type=Path, required=True)
    args = parser.parse_args()
    status_addr = symbol_address(args.nm, args.elf,
                                 r"^([0-9a-f]+) 00000028 B g_status$")
    edges_addr = symbol_address(args.nm, args.elf,
                                r"^([0-9a-f]+) 00000004 b direct_events$")
    recording = args.image.with_suffix(".direct-button.wav").resolve()
    command = [str(args.qemu.resolve()), "-M", "play-plus,audiodev=play",
               "-audiodev", f"wav,id=play,path={recording}",
               "-display", "none", "-monitor", "none", "-serial", "null",
               "-qmp", "stdio", "-kernel", str(args.image.resolve()),
               "-drive", f"if=sd,format=raw,file={args.sd_card.resolve()},snapshot=on"]
    proc = subprocess.Popen(command, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True,
                            env=dict(os.environ, PLAY_BOOTLOADER_CLOCKS="1"))
    try:
        greeting = proc.stdout.readline()
        if not greeting or "QMP" not in json.loads(greeting):
            raise RuntimeError("Play+ QMP greeting missing")
        reply(proc, {"execute": "qmp_capabilities"})
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            status = memory(proc, status_addr, 40).split(b"\0", 1)[0]
            if status == b"RESUMED COMPOSER.SYN":
                break
            time.sleep(.1)
        else:
            raise RuntimeError(f"Play+ project status {status!r}")
        await_count(proc, edges_addr, 0)
        if int.from_bytes(memory(proc, 0x401b8008, 4), "little") & (1 << 20):
            raise RuntimeError("Play+ direct input started high")
        key(proc, True)
        await_count(proc, edges_addr, 1)
        if not int.from_bytes(memory(proc, 0x401b8008, 4), "little") & (1 << 20):
            raise RuntimeError("Play+ GPIO1_IO20 stayed low on press")
        key(proc, False)
        await_count(proc, edges_addr, 2)
        if int.from_bytes(memory(proc, 0x401b8008, 4), "little") & (1 << 20):
            raise RuntimeError("Play+ GPIO1_IO20 stayed high on release")
        reply(proc, {"execute": "quit"})
        proc.wait(timeout=10)
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=10)
    print("play-plus: direct GPIO1_IO20 press and release reached SDK input")


if __name__ == "__main__":
    main()
