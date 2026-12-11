#!/usr/bin/env python3
"""Boot the K66 Moth image with a serialized project in PlayEmu QEMU."""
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
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--sd-card", type=Path, required=True)
    args = parser.parse_args()
    status_addr = symbol_address(args.nm, args.elf.resolve(),
                                 r"^([0-9a-f]+) 00000028 B g_status$")
    playing_addr = symbol_address(args.nm, args.elf.resolve(),
                                  r"^([0-9a-f]+) 00000004 B g_playing$")
    log = args.image.with_suffix(".integration.log").resolve()
    recording = args.image.with_suffix(".integration.wav").resolve()
    recording.unlink(missing_ok=True)
    command = [str(args.qemu.resolve()), "-M", "play-k66,audiodev=play",
               "-audiodev", f"wav,id=play,path={recording}",
               "-display", "none", "-serial", "none", "-monitor", "none",
               "-qmp", "stdio", "-kernel", str(args.image.resolve()),
               "-drive", f"if=sd,format=raw,file={args.sd_card.resolve()},snapshot=on",
               "-d", "unimp", "-D", str(log)]
    proc = subprocess.Popen(command, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, env=os.environ.copy())
    try:
        greeting = proc.stdout.readline()
        if not greeting or "QMP" not in json.loads(greeting):
            raise RuntimeError("QEMU QMP greeting missing")
        reply(proc, {"execute": "qmp_capabilities"})
        deadline = time.monotonic() + 20.0
        status = b""
        while time.monotonic() < deadline:
            status = memory(proc, status_addr, 40).split(b"\0", 1)[0]
            if status == b"RESUMED COMPOSER.SYN":
                break
            time.sleep(0.1)
        else:
            raise RuntimeError(f"K66 project status {status!r}")
        pointer(proc, 340, 410)
        for down in (True, False):
            reply(proc, {"execute": "input-send-event", "arguments": {"events": [
                {"type": "btn", "data": {"button": "left", "down": down}}
            ]}})
            time.sleep(0.3)
        time.sleep(4)
        if int.from_bytes(memory(proc, playing_addr, 4), "little") != 1:
            raise RuntimeError("K66 Play key did not start transport")
    finally:
        proc.terminate()
        proc.communicate(timeout=3)
    output = log.read_text(errors="replace")
    if output.count("display swap") < 2 or output.count("DMA1 half interrupt") < 2:
        raise RuntimeError(f"K66 missing display/audio activity; {log}")
    with wave.open(str(recording)) as wav:
        pcm = array.array("h")
        pcm.frombytes(wav.readframes(wav.getnframes()))
        if (wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) != \
                (2, 2, 44100) or max(map(abs, pcm), default=0) < 1000:
            raise RuntimeError("K66 loaded project produced no audible PCM")
    print("play-k66: project, display and audible PCM passed")


if __name__ == "__main__":
    main()
