#!/usr/bin/env python3
"""Boot a raw Moth M7 image through PlayEmu's loader clock handoff."""
import argparse
import os
import subprocess
from pathlib import Path


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--machine", choices=("play-rt", "play-plus"),
                        required=True)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    log = args.image.with_suffix(".qemu.log").resolve()
    command = [str(args.qemu.resolve()), "-M", args.machine,
               "-display", "none", "-serial", "none", "-monitor", "none",
               "-kernel", str(args.image.resolve()), "-d", "unimp",
               "-D", str(log)]
    try:
        subprocess.run(command, check=True, timeout=6,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                       stderr=subprocess.PIPE,
                       env=dict(os.environ, PLAY_BOOTLOADER_CLOCKS="1"))
    except subprocess.TimeoutExpired:
        pass  # The app remains running; inspect the bounded boot interval.
    output = log.read_text(errors="replace")
    swaps = output.count("display swap")
    audio = output.count("DMA0 half interrupt")
    if swaps < 2 or audio < 2:
        raise RuntimeError(f"{args.machine}: display swaps={swaps}, "
                           f"audio interrupts={audio}; see {log}")
    print(f"{args.machine}: Moth boot reached {swaps} display swaps "
          f"and {audio} audio interrupts")


if __name__ == "__main__":
    main()
