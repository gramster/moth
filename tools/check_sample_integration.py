#!/usr/bin/env python3
"""Exercise Moth's sample restore and playback on a PlayEmu board."""
import argparse
import array
import json
import os
import subprocess
import time
import wave
from pathlib import Path

from check_m7_integration import memory, pointer, reply, symbol_address


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--nm", type=Path, required=True)
    parser.add_argument("--machine", choices=("play-k66", "play-rt", "play-plus"),
                        required=True)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--sd-card", type=Path, required=True)
    args = parser.parse_args()
    status_addr = symbol_address(args.nm, args.elf,
                                 r"^([0-9a-f]+) 00000028 B g_status$")
    pool_addr = symbol_address(args.nm, args.elf,
                               r"^([0-9a-f]+) 00000004 b s_pool_count$")
    pending_addr = symbol_address(args.nm, args.elf,
                                  r"^([0-9a-f]+) 00000001 B g_sample_restore_pending$")
    track_addr = symbol_address(args.nm, args.elf,
                                r"^([0-9a-f]+) 00000004 d g_sample_restore_track$")
    resume_addr = symbol_address(args.nm, args.elf,
                                 r"^([0-9a-f]+) 00000001 b s_resume_valid$")
    playing_addr = symbol_address(args.nm, args.elf,
                                  r"^([0-9a-f]+) 00000004 B g_playing$")
    recording = args.image.with_suffix(".sample.wav").resolve()
    log = args.image.with_suffix(".sample.log").resolve()
    recording.unlink(missing_ok=True)
    command = [str(args.qemu.resolve()), "-M", f"{args.machine},audiodev=play",
               "-audiodev", f"wav,id=play,path={recording}",
               "-display", "none", "-monitor", "none", "-serial", "null",
               "-qmp", "stdio", "-kernel", str(args.image.resolve()),
               "-drive", f"if=sd,format=raw,file={args.sd_card.resolve()},snapshot=on",
               "-d", "unimp", "-D", str(log)]
    env = os.environ.copy()
    if args.machine != "play-k66":
        env["PLAY_BOOTLOADER_CLOCKS"] = "1"
    proc = subprocess.Popen(command, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, env=env)
    try:
        greeting = proc.stdout.readline()
        if not greeting or "QMP" not in json.loads(greeting):
            raise RuntimeError(f"{args.machine}: QMP greeting missing")
        reply(proc, {"execute": "qmp_capabilities"})
        deadline = time.monotonic() + 25
        status = b""
        while time.monotonic() < deadline:
            status = memory(proc, status_addr, 40).split(b"\0", 1)[0]
            count = int.from_bytes(memory(proc, pool_addr, 4), "little")
            if status == b"RESUMED COMPOSER.SYN" and count == 1:
                break
            time.sleep(.1)
        if status != b"RESUMED COMPOSER.SYN" or count != 1:
            pending = memory(proc, pending_addr, 1)[0]
            track = int.from_bytes(memory(proc, track_addr, 4), "little")
            raise RuntimeError(f"{args.machine}: sample restore failed: "
                               f"status={status!r}, pool_count={count}, "
                               f"pending={pending}, track={track}")
        if memory(proc, resume_addr, 1) != b"\x01":
            raise RuntimeError(f"{args.machine}: SD resume record was not committed")
        pointer(proc, 340, 410)
        for down in (True, False):
            reply(proc, {"execute": "input-send-event", "arguments": {"events": [
                {"type": "btn", "data": {"button": "left", "down": down}}
            ]}})
            time.sleep(.3)
        time.sleep(3)
        if int.from_bytes(memory(proc, playing_addr, 4), "little") != 1:
            raise RuntimeError(f"{args.machine}: Play did not start")
        reply(proc, {"execute": "quit"})
        proc.wait(timeout=10)
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=10)
    with wave.open(str(recording), "rb") as wav:
        pcm = array.array("h", wav.readframes(wav.getnframes()))
        if (wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) != \
                (2, 2, 44100) or max(map(abs, pcm), default=0) < 1000:
            raise RuntimeError(f"{args.machine}: restored sample produced no audible PCM")
    print(f"{args.machine}: sample restored from SD and produced audible PCM")


if __name__ == "__main__":
    main()
