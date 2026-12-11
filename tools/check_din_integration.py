#!/usr/bin/env python3
"""Exercise the complete Moth DIN MIDI path in PlayEmu QEMU."""
import argparse
import json
import os
import socket
import struct
import subprocess
import time
from pathlib import Path

from check_m7_integration import memory, pointer, reply, symbol_address


def wait_volume(proc, address, expected, machine):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        value = struct.unpack("<f", memory(proc, address, 4))[0]
        if value == expected:
            return
        time.sleep(.05)
    raise RuntimeError(f"{machine}: DIN CC7 did not set volume to {expected}: {value}")


def wait_byte(sock, value, machine):
    deadline = time.monotonic() + 5
    received = bytearray()
    sock.settimeout(.2)
    while time.monotonic() < deadline:
        try:
            received.extend(sock.recv(4096))
        except socket.timeout:
            pass
        if value in received:
            return received
    raise RuntimeError(f"{machine}: DIN byte {value:#x} missing in {received.hex()}")


def press_play(proc):
    pointer(proc, 340, 410)
    for down in (True, False):
        reply(proc, {"execute": "input-send-event", "arguments": {"events": [
            {"type": "btn", "data": {"button": "left", "down": down}}
        ]}})
        time.sleep(.3)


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
    volume_addr = symbol_address(args.nm, args.elf,
                                 r"^([0-9a-f]+) 00000040 B g_u1_trk_base_vol$")
    playing_addr = symbol_address(args.nm, args.elf,
                                  r"^([0-9a-f]+) 00000004 B g_playing$")
    sock_path = args.image.with_suffix(".din.sock").resolve()
    recording = args.image.with_suffix(".din.wav").resolve()
    sock_path.unlink(missing_ok=True)
    recording.unlink(missing_ok=True)
    command = [str(args.qemu.resolve()), "-M", f"{args.machine},audiodev=play",
               "-audiodev", f"wav,id=play,path={recording}",
               "-display", "none", "-monitor", "none",
               "-chardev", f"socket,id=din,path={sock_path},server=on,wait=off",
               "-serial", "chardev:din", "-serial", "null", "-qmp", "stdio",
               "-kernel", str(args.image.resolve()),
               "-drive", f"if=sd,format=raw,file={args.sd_card.resolve()},snapshot=on"]
    env = os.environ.copy()
    if args.machine != "play-k66":
        env["PLAY_BOOTLOADER_CLOCKS"] = "1"
    proc = subprocess.Popen(command, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, env=env)
    din = socket.socket(socket.AF_UNIX)
    try:
        greeting = proc.stdout.readline()
        if not greeting or "QMP" not in json.loads(greeting):
            raise RuntimeError(f"{args.machine}: QMP greeting missing")
        reply(proc, {"execute": "qmp_capabilities"})
        deadline = time.monotonic() + 5
        while True:
            try:
                din.connect(str(sock_path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if time.monotonic() >= deadline:
                    raise
                time.sleep(.05)
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            status = memory(proc, status_addr, 40).split(b"\0", 1)[0]
            if status == b"RESUMED COMPOSER.SYN":
                break
            time.sleep(.1)
        else:
            raise RuntimeError(f"{args.machine}: project status {status!r}")
        din.sendall(bytes.fromhex("b0 07 00"))
        wait_volume(proc, volume_addr, 0.0, args.machine)
        din.sendall(bytes.fromhex("b0 07 7f"))
        wait_volume(proc, volume_addr, 1.0, args.machine)
        press_play(proc)
        if int.from_bytes(memory(proc, playing_addr, 4), "little") != 1:
            raise RuntimeError(f"{args.machine}: Play did not start")
        output = wait_byte(din, 0xfa, args.machine)
        if 0xf8 not in output:
            output.extend(wait_byte(din, 0xf8, args.machine))
        press_play(proc)
        if int.from_bytes(memory(proc, playing_addr, 4), "little") != 0:
            raise RuntimeError(f"{args.machine}: Stop did not stop")
        wait_byte(din, 0xfc, args.machine)
        reply(proc, {"execute": "quit"})
        proc.wait(timeout=10)
    finally:
        din.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=10)
        sock_path.unlink(missing_ok=True)
    print(f"{args.machine}: DIN CC7 input and Start/Clock/Stop output passed")


if __name__ == "__main__":
    main()
