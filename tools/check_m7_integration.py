#!/usr/bin/env python3
"""Check a real Moth project and button event in PlayEmu QEMU."""
import argparse
import json
import os
import re
import subprocess
import time
from pathlib import Path


def symbol_address(nm, elf, expression):
    listing = subprocess.check_output([str(nm), "-S", str(elf)], text=True)
    match = re.search(expression, listing, re.MULTILINE)
    if not match:
        raise RuntimeError(f"symbol missing in {elf}: {expression}")
    return int(match.group(1), 16)


def reply(proc, command):
    proc.stdin.write(json.dumps(command) + "\n")
    proc.stdin.flush()
    while True:
        line = proc.stdout.readline()
        if not line:
            raise RuntimeError("QEMU closed QMP")
        message = json.loads(line)
        if "error" in message:
            raise RuntimeError(str(message["error"]))
        if "return" in message:
            return message["return"]


def memory(proc, address, count):
    result = reply(proc, {"execute": "human-monitor-command",
                          "arguments": {"command-line":
                                        f"xp /{count}bx 0x{address:x}"}})
    values = [int(item, 16) for item in
              re.findall(r"0x([0-9a-fA-F]{2})\b", result)]
    if len(values) < count:
        raise RuntimeError(f"short QEMU memory read at 0x{address:x}")
    return bytes(values[:count])


def shift(proc, down):
    reply(proc, {"execute": "input-send-event", "arguments": {"events": [
        {"type": "key", "data": {"down": down,
                                  "key": {"type": "qcode", "data": "shift"}}}
    ]}})


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--nm", type=Path, required=True)
    parser.add_argument("--machine", choices=("play-rt", "play-plus"),
                        required=True)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--sd-card", type=Path, required=True)
    args = parser.parse_args()
    elf = args.elf.resolve()
    status_addr = symbol_address(args.nm, elf,
                                 r"^([0-9a-f]+) 00000028 B g_status$")
    stable_addr = symbol_address(args.nm, elf,
                                 r"^([0-9a-f]+) 0000000c b stable$")
    log = args.image.with_suffix(".integration.log").resolve()
    command = [str(args.qemu.resolve()), "-M", args.machine,
               "-display", "none", "-serial", "none", "-monitor", "none",
               "-qmp", "stdio", "-kernel", str(args.image.resolve()),
               "-drive", f"if=sd,format=raw,file={args.sd_card.resolve()},snapshot=on",
               "-d", "unimp", "-D", str(log)]
    proc = subprocess.Popen(command, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True,
                            env=dict(os.environ, PLAY_BOOTLOADER_CLOCKS="1"))
    try:
        greeting = proc.stdout.readline()
        if not greeting or "QMP" not in json.loads(greeting):
            raise RuntimeError("QEMU QMP greeting missing")
        reply(proc, {"execute": "qmp_capabilities"})
        deadline = time.monotonic() + 8.0
        status = b""
        while time.monotonic() < deadline:
            status = memory(proc, status_addr, 40).split(b"\0", 1)[0]
            if status == b"RESUMED COMPOSER.SYN":
                break
            time.sleep(0.1)
        else:
            raise RuntimeError(f"{args.machine}: project status {status!r}")
        if memory(proc, stable_addr, 12)[10] != 0:
            raise RuntimeError("Shift was down before input")
        shift(proc, True)
        time.sleep(1.5)
        if memory(proc, stable_addr, 12)[10] != 1:
            raise RuntimeError(f"{args.machine}: Shift press not debounced")
        shift(proc, False)
        time.sleep(1.5)
        if memory(proc, stable_addr, 12)[10] != 0:
            raise RuntimeError(f"{args.machine}: Shift release not debounced")
    finally:
        proc.terminate()
        proc.communicate(timeout=3)
    output = log.read_text(errors="replace")
    if output.count("display swap") < 2 or output.count("DMA0 half interrupt") < 2:
        raise RuntimeError(f"{args.machine}: missing display/audio activity; {log}")
    print(f"{args.machine}: project loaded, Shift press/release, display and audio passed")


if __name__ == "__main__":
    main()
