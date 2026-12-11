#!/usr/bin/env python3
"""Cut power during a project save and verify the previous file survives."""
import argparse
import hashlib
import shutil
import sys
import time
from pathlib import Path

from check_m7_integration import pointer, reply, symbol_address
from check_save_integration import boot, pad, status, stop, wait_for

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "sdk/tests/fat32"))
from fat32_reader import Fat32  # noqa: E402


def file_digest(card):
    fs = Fat32(card)
    try:
        return hashlib.sha256(fs.read_file("COMPOSER.SYN")).digest()
    finally:
        fs.close()


def has_file(card, name):
    fs = Fat32(card)
    try:
        try:
            fs._find(name)
            return True
        except FileNotFoundError:
            return False
    finally:
        fs.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--qemu", type=Path, required=True)
    ap.add_argument("--nm", type=Path, required=True)
    ap.add_argument("--machine", choices=("play-k66", "play-rt", "play-plus"),
                    required=True)
    ap.add_argument("--elf", type=Path, required=True)
    ap.add_argument("--image", type=Path, required=True)
    ap.add_argument("--sd-card", type=Path, required=True)
    ap.add_argument("--min-percent", type=int, default=1)
    args = ap.parse_args()
    if not 1 <= args.min_percent <= 99:
        ap.error("--min-percent must be between 1 and 99")
    status_addr = symbol_address(args.nm, args.elf.resolve(),
                                 r"^([0-9a-f]+) 00000028 B g_status$")
    card = Path(__file__).resolve().parents[1] / "build" / \
           f"{args.machine}-interrupted-card.img"
    shutil.copyfile(args.sd_card, card)
    original_digest = file_digest(card)
    proc = None
    try:
        proc = boot(args, card, "interrupt")
        wait_for(proc, status_addr, b"RESUMED COMPOSER.SYN", "initial load")
        pad(proc, 5, 19)
        pad(proc, 0, 0)
        wait_for(proc, status_addr, b"MUTE T01 ON", "mute")
        pointer(proc, round((1862 + 66) * 2 / 3),
                round((354 + 66) * 2 / 3))
        reply(proc, {"execute": "input-send-event", "arguments": {"events": [
            {"type": "btn", "data": {"button": "left", "down": True}}
        ]}})
        deadline = time.monotonic() + 10
        progress = b""
        percent = 0
        while time.monotonic() < deadline:
            progress = status(proc, status_addr)
            if progress.startswith(b"SAVING ") and progress.endswith(b"%"):
                percent = int(progress[7:-1])
                if args.min_percent <= percent < 100:
                    break
            if progress.startswith(b"SAVED "):
                raise RuntimeError("save completed before power cut")
        else:
            raise RuntimeError(f"partial save progress not observed: {progress!r}")
        reply(proc, {"execute": "stop"})
        stop(proc)
        proc = None
        if file_digest(card) != original_digest:
            raise RuntimeError("interrupted save replaced the old project")
        proc = boot(args, card, "recover")
        wait_for(proc, status_addr, b"RESUMED COMPOSER.SYN", "recovery")
        pad(proc, 5, 19)
        pad(proc, 0, 0)
        wait_for(proc, status_addr, b"MUTE T01 ON", "old project")
    finally:
        stop(proc)
    if file_digest(card) != original_digest or has_file(card, "COMPOSER.TMP"):
        raise RuntimeError("recovery did not preserve the old file and remove TMP")
    card.unlink()
    print(f"{args.machine}: cut at {percent}%, old project retained after reboot")


if __name__ == "__main__":
    main()
