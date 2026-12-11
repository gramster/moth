#!/usr/bin/env python3
"""Boot the K66 Moth image with a serialized project in PlayEmu QEMU."""
import argparse
import array
import json
import os
import socket
import struct
import subprocess
import time
import wave
from pathlib import Path

from check_m7_integration import (check_knobs, check_pads, memory, pointer, wheel,
                                  reply, symbol_address)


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
    usb_configured_addr = symbol_address(args.nm, args.elf.resolve(),
                                         r"^([0-9a-f]+) 00000001 b configured$")
    track_volume_addr = symbol_address(args.nm, args.elf.resolve(),
                                       r"^([0-9a-f]+) 00000040 B g_u1_trk_base_vol$")
    knob_addr = symbol_address(args.nm, args.elf.resolve(),
                               r"^([0-9a-f]+) 0000001e b raw_a$")
    mode_addr = symbol_address(args.nm, args.elf.resolve(),
                               r"^([0-9a-f]+) [0-9a-f]+ B g_u1$")
    track_addr = symbol_address(args.nm, args.elf.resolve(),
                                r"^([0-9a-f]+) 00000004 B g_track$")
    keypad_status_addr = symbol_address(args.nm, args.elf.resolve(),
                                        r"^([0-9a-f]+) 00000034 b kp$")
    encoder_addr = symbol_address(args.nm, args.elf.resolve(),
                                  r"^([0-9a-f]+) 00000004 b count$")
    log = args.image.with_suffix(".integration.log").resolve()
    recording = args.image.with_suffix(".integration.wav").resolve()
    socket_path = args.image.with_suffix(".integration.sock").resolve()
    socket_path.unlink(missing_ok=True)
    recording.unlink(missing_ok=True)
    command = [str(args.qemu.resolve()), "-M", "play-k66,audiodev=play",
               "-audiodev", f"wav,id=play,path={recording}",
               "-display", "none", "-monitor", "none",
               "-chardev", f"socket,id=midi,path={socket_path},server=on,wait=off",
               "-serial", "null", "-serial", "chardev:midi",
               "-qmp", "stdio", "-kernel", str(args.image.resolve()),
               "-drive", f"if=sd,format=raw,file={args.sd_card.resolve()},snapshot=on",
               "-d", "unimp", "-D", str(log)]
    proc = subprocess.Popen(command, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, env=os.environ.copy())
    midi_socket = None
    try:
        greeting = proc.stdout.readline()
        if not greeting or "QMP" not in json.loads(greeting):
            raise RuntimeError("QEMU QMP greeting missing")
        reply(proc, {"execute": "qmp_capabilities"})
        midi_socket = socket.socket(socket.AF_UNIX)
        connect_deadline = time.monotonic() + 5.0
        while True:
            try:
                midi_socket.connect(str(socket_path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if time.monotonic() >= connect_deadline:
                    raise
                time.sleep(0.05)
        deadline = time.monotonic() + 20.0
        status = b""
        while time.monotonic() < deadline:
            status = memory(proc, status_addr, 40).split(b"\0", 1)[0]
            if status == b"RESUMED COMPOSER.SYN":
                break
            time.sleep(0.1)
        else:
            raise RuntimeError(f"K66 project status {status!r}")
        usb_deadline = time.monotonic() + 10.0
        while not memory(proc, usb_configured_addr, 1)[0]:
            if time.monotonic() >= usb_deadline:
                raise RuntimeError("K66 USB MIDI did not enumerate")
            time.sleep(.1)
        midi_socket.sendall(bytes.fromhex("0b b0 07 00"))
        cc_deadline = time.monotonic() + 8.0
        while True:
            volume_zero = struct.unpack("<f", memory(proc, track_volume_addr, 4))[0]
            if volume_zero == 0.0 or time.monotonic() >= cc_deadline:
                break
            time.sleep(.1)
        midi_socket.sendall(bytes.fromhex("0b b0 07 7f"))
        cc_deadline = time.monotonic() + 4.0
        while True:
            volume_full = struct.unpack("<f", memory(proc, track_volume_addr, 4))[0]
            if volume_full == 1.0 or time.monotonic() >= cc_deadline:
                break
            time.sleep(.1)
        if volume_zero != 0.0 or volume_full != 1.0:
            raise RuntimeError(f"K66 USB CC7 volume {volume_zero} -> {volume_full}")
        check_pads(proc, mode_addr, status_addr, track_addr, "play-k66")
        if int.from_bytes(memory(proc, keypad_status_addr + 12, 4), "little") < 8:
            raise RuntimeError("K66 keypad status did not count pad events")
        check_knobs(proc, knob_addr, "play-k66")
        pointer(proc, 117, 410)
        before = int.from_bytes(memory(proc, encoder_addr, 4), "little",
                                signed=True)
        wheel(proc)
        time.sleep(0.5)
        after = int.from_bytes(memory(proc, encoder_addr, 4), "little",
                               signed=True)
        if after != before + 1:
            raise RuntimeError(f"K66 encoder count {before} -> {after}")
        pointer(proc, 340, 410)
        for down in (True, False):
            reply(proc, {"execute": "input-send-event", "arguments": {"events": [
                {"type": "btn", "data": {"button": "left", "down": down}}
            ]}})
            time.sleep(0.3)
        time.sleep(4)
        if int.from_bytes(memory(proc, playing_addr, 4), "little") != 1:
            raise RuntimeError("K66 Play key did not start transport")
        midi_socket.settimeout(.2)
        packets = bytearray()
        midi_deadline = time.monotonic() + 2.0
        while time.monotonic() < midi_deadline:
            try:
                packets.extend(midi_socket.recv(4096))
            except socket.timeout:
                pass
        if bytes.fromhex("0f fa 00 00") not in packets or \
                bytes.fromhex("0f f8 00 00") not in packets:
            raise RuntimeError("K66 USB transport/clock output missing")
        for down in (True, False):
            reply(proc, {"execute": "input-send-event", "arguments": {"events": [
                {"type": "btn", "data": {"button": "left", "down": down}}
            ]}})
            time.sleep(.3)
        stop_deadline = time.monotonic() + 3.0
        while int.from_bytes(memory(proc, playing_addr, 4), "little") != 0:
            if time.monotonic() >= stop_deadline:
                raise RuntimeError("K66 Play key did not stop transport")
            time.sleep(.1)
        packets = bytearray()
        midi_deadline = time.monotonic() + 1.0
        while time.monotonic() < midi_deadline:
            try:
                packets.extend(midi_socket.recv(4096))
            except socket.timeout:
                pass
        if bytes.fromhex("0f fc 00 00") not in packets:
            raise RuntimeError("K66 USB Stop output missing")
    finally:
        if midi_socket is not None:
            midi_socket.close()
        proc.terminate()
        proc.communicate(timeout=3)
        socket_path.unlink(missing_ok=True)
    output = log.read_text(errors="replace")
    if output.count("display swap") < 2 or output.count("DMA1 half interrupt") < 2:
        raise RuntimeError(f"K66 missing display/audio activity; {log}")
    with wave.open(str(recording)) as wav:
        pcm = array.array("h")
        pcm.frombytes(wav.readframes(wav.getnframes()))
        if (wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) != \
                (2, 2, 44100) or max(map(abs, pcm), default=0) < 1000:
            raise RuntimeError("K66 loaded project produced no audible PCM")
        tail = pcm[-wav.getframerate() * wav.getnchannels() // 2:]
        if max(map(abs, tail), default=0) >= 100:
            raise RuntimeError("K66 audio remained active after Stop")
    print("play-k66: project, controls, USB MIDI, display and audible PCM passed")


if __name__ == "__main__":
    main()
