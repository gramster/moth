#!/usr/bin/env python3
"""Save a project on an emulated Play, reboot, and verify the saved edit."""
import argparse
import json
import os
import shutil
import subprocess
import time
from pathlib import Path

from check_m7_integration import memory, pointer, reply, symbol_address


def status(proc, address):
    return memory(proc, address, 40).split(b"\0", 1)[0]


def wait_for(proc, address, expected, label, seconds=8):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        value = status(proc, address)
        if value.startswith(expected):
            return value
        time.sleep(.1)
    raise RuntimeError(f"{label}: expected {expected!r}, got {value!r}")


def click(proc, x, y):
    pointer(proc, x, y)
    for down in (True, False):
        reply(proc, {"execute": "input-send-event", "arguments": {"events": [
            {"type": "btn", "data": {"button": "left", "down": down}}
        ]}})
        time.sleep(.35)


def pad(proc, row, col):
    xs = [127, 232, 336, 440, 544, 649, 753, 857, 961, 1065,
          1170, 1274, 1373, 1477, 1581, 1685, 1790, 1894, 1998, 2102]
    ys = [758, 862, 966, 1071, 1178, 1282, 1386, 1490]
    click(proc, round((xs[col] + 42) * 2 / 3),
          round((ys[row] + 41) * 2 / 3))


def boot(args, card, run):
    recording = card.with_suffix(f".{run}.wav")
    log = card.with_suffix(f".{run}.log")
    command = [str(args.qemu.resolve()), "-M", f"{args.machine},audiodev=play",
               "-audiodev", f"wav,id=play,path={recording}",
               "-display", "none", "-monitor", "none", "-serial", "null",
               "-qmp", "stdio", "-kernel", str(args.image.resolve()),
               "-drive", f"if=sd,format=raw,file={card},snapshot=off",
               "-d", "unimp", "-D", str(log)]
    proc = subprocess.Popen(command, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True,
                            env=dict(os.environ, PLAY_BOOTLOADER_CLOCKS="1"))
    greeting = proc.stdout.readline()
    if not greeting or "QMP" not in json.loads(greeting):
        raise RuntimeError(f"{args.machine}: QMP greeting missing")
    reply(proc, {"execute": "qmp_capabilities"})
    return proc


def stop(proc):
    if proc is None:
        return
    proc.terminate()
    try:
        proc.communicate(timeout=3)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.communicate()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--qemu", type=Path, required=True)
    ap.add_argument("--nm", type=Path, required=True)
    ap.add_argument("--machine", choices=("play-k66", "play-rt", "play-plus"),
                    required=True)
    ap.add_argument("--elf", type=Path, required=True)
    ap.add_argument("--image", type=Path, required=True)
    ap.add_argument("--sd-card", type=Path, required=True)
    args = ap.parse_args()
    status_addr = symbol_address(args.nm, args.elf.resolve(),
                                 r"^([0-9a-f]+) 00000028 B g_status$")
    mode_addr = symbol_address(args.nm, args.elf.resolve(),
                               r"^([0-9a-f]+) [0-9a-f]+ B g_u1$")
    card = Path(__file__).resolve().parents[1] / "build" / \
           f"{args.machine}-save-card.img"
    shutil.copyfile(args.sd_card, card)
    proc = None
    try:
        proc = boot(args, card, "save")
        wait_for(proc, status_addr, b"RESUMED COMPOSER.SYN", "initial load")
        pad(proc, 5, 19)  # MIX on the right keypad
        if memory(proc, mode_addr, 4) != (3).to_bytes(4, "little"):
            raise RuntimeError(f"{args.machine}: MIX did not open")
        pad(proc, 0, 0)  # Track 1 mute on the left keypad
        wait_for(proc, status_addr, b"MUTE T01 ON", "mute")
        pad(proc, 1, 1)  # Track 2 solo must survive the same save.
        wait_for(proc, status_addr, b"SOLO T02 ON", "solo")
        # Save is the third right-side button, mux channel 4 / event ID 12.
        click(proc, round((1862 + 66) * 2 / 3), round((354 + 66) * 2 / 3))
        wait_for(proc, status_addr, b"SAVED ", "save", seconds=30)
        stop(proc)
        proc = boot(args, card, "reload")
        wait_for(proc, status_addr, b"RESUMED COMPOSER.SYN", "reload")
        pad(proc, 5, 19)
        if memory(proc, mode_addr, 4) != (3).to_bytes(4, "little"):
            raise RuntimeError(f"{args.machine}: MIX did not reopen")
        pad(proc, 0, 0)
        wait_for(proc, status_addr, b"MUTE T01 OFF", "restored mute")
        pad(proc, 1, 1)
        wait_for(proc, status_addr, b"SOLO T02 OFF", "restored solo")
    finally:
        stop(proc)
    card.unlink()
    print(f"{args.machine}: project save, reboot and restored mute/solo passed")


if __name__ == "__main__":
    main()
