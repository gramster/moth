#!/usr/bin/env python3
"""Save a project while audio runs in PlayEmu QEMU."""
import argparse
import array
import shutil
import time
import wave
from pathlib import Path

from check_m7_integration import symbol_address, u32
from check_save_integration import boot, click, stop, wait_for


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
    elf = args.elf.resolve()
    def address(name):
        return symbol_address(args.nm, elf,
                              rf"^([0-9a-f]+) 00000004 [Bb] {name}$")

    status_addr = symbol_address(args.nm, elf,
                                 r"^([0-9a-f]+) 00000028 B g_status$")
    playing_addr = address("g_playing")
    callbacks_addr = address("hal_audio_cb_count")
    period_addr = address("g_audio_period_cycles")
    underruns_addr = address("hal_audio_underruns")
    isr_max_addr = address("hal_audio_isr_cycles_max")
    card = Path(__file__).resolve().parents[1] / "build" / \
           f"{args.machine}-live-save-card.img"
    shutil.copyfile(args.sd_card, card)
    recording = card.with_suffix(".live.wav")
    recording.unlink(missing_ok=True)
    proc = None
    try:
        proc = boot(args, card, "live")
        wait_for(proc, status_addr, b"RESUMED COMPOSER.SYN", "initial load")
        click(proc, 340, 410)  # Play/Stop button
        if u32(proc, playing_addr) != 1:
            raise RuntimeError(f"{args.machine}: transport did not start")
        time.sleep(1)
        before = u32(proc, callbacks_addr)
        click(proc, round((1862 + 66) * 2 / 3), round((354 + 66) * 2 / 3))
        wait_for(proc, status_addr, b"SAVED ", "live save", seconds=30)
        after = u32(proc, callbacks_addr)
        period = u32(proc, period_addr)
        worst = u32(proc, isr_max_addr)
        underruns = u32(proc, underruns_addr)
        if u32(proc, playing_addr) != 1 or after - before < 20:
            raise RuntimeError(f"{args.machine}: playback stalled during save "
                               f"({before} -> {after} callbacks)")
        if underruns or worst == 0 or worst >= period:
            raise RuntimeError(f"{args.machine}: audio deadline during save "
                               f"ISR={worst} period={period} underruns={underruns}")
        click(proc, 340, 410)
        if u32(proc, playing_addr) != 0:
            raise RuntimeError(f"{args.machine}: transport did not stop")
        time.sleep(.7)
    finally:
        stop(proc)
    with wave.open(str(recording)) as wav:
        pcm = array.array("h")
        pcm.frombytes(wav.readframes(wav.getnframes()))
        # The virtual WAV backend emits one 128-frame block per callback.
        # Check the block range bracketed by the save, not just earlier music.
        during = pcm[before * 128 * 2:after * 128 * 2]
        tail = pcm[-wav.getframerate() * wav.getnchannels() // 2:]
        if (wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) != \
                (2, 2, 44100) or max(map(abs, pcm), default=0) < 1000 or \
                len(during) < 20 * 128 * 2 or \
                max(map(abs, during), default=0) < 1000 or \
                max(map(abs, tail), default=0) >= 100:
            raise RuntimeError(f"{args.machine}: invalid recorded playback or stop tail")
    card.unlink()
    print(f"{args.machine}: live save passed, {after - before} callbacks, "
          f"ISR max {worst}/{period} cycles, {underruns} underruns")


if __name__ == "__main__":
    main()
