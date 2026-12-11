#!/usr/bin/env python3
"""Check a real Moth project and controls in PlayEmu QEMU."""
import argparse
import array
import hashlib
import json
import os
import re
import socket
import struct
import subprocess
import time
import wave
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


def u32(proc, address):
    return int.from_bytes(memory(proc, address, 4), "little")


def led_frame(path, machine):
    deadline = time.monotonic() + 3.0
    while True:
        try:
            data = path.read_bytes()
        except FileNotFoundError:
            data = b""
        if len(data) == 8 + 322 * 3 and data[:8] == b"PLED0001":
            frame = data[8:]
            if any(frame) and all(frame[i:i + 3] == frame[i + 3:i + 6]
                                  for i in range(0, len(frame), 6)):
                return frame
        if time.monotonic() >= deadline:
            raise RuntimeError(f"{machine}: no valid colored LED frame at {path}")
        time.sleep(.05)


def shift(proc, down):
    reply(proc, {"execute": "input-send-event", "arguments": {"events": [
        {"type": "key", "data": {"down": down,
                                  "key": {"type": "qcode", "data": "shift"}}}
    ]}})


def pointer(proc, x, y):
    # QMP absolute coordinates are 0..32767; the headless Play panel is
    # 1536x1128. These positions land on the first knob and main encoder.
    events = []
    for axis, position, limit in (("x", x, 1535), ("y", y, 1127)):
        events.append({"type": "abs", "data": {
            "axis": axis, "value": round(position * 32767 / limit)}})
    reply(proc, {"execute": "input-send-event", "arguments": {"events": events}})


def wheel(proc):
    reply(proc, {"execute": "input-send-event", "arguments": {"events": [
        {"type": "btn", "data": {"button": "wheel-up", "down": True}},
        {"type": "btn", "data": {"button": "wheel-up", "down": False}}
    ]}})


def check_knobs(proc, raw_a_addr, machine):
    # The panel's 15 knob centers, from PlayEmu's 2304x1692 skin at 2/3.
    for knob in range(15):
        x = round((([839, 1049, 1259, 1470, 1680][knob % 5] + 50) * 2) / 3)
        y = round((([175, 370, 565][knob // 5] + 50) * 2) / 3)
        pointer(proc, x, y)
        address = raw_a_addr + knob * 2
        before = memory(proc, address, 2)
        wheel(proc)
        deadline = time.monotonic() + 2.0
        while memory(proc, address, 2) == before:
            if time.monotonic() >= deadline:
                raise RuntimeError(f"{machine}: knob {knob} ADC stayed flat")
            time.sleep(.05)


def check_pads(proc, mode_addr, status_addr, track_addr, machine,
               led_path=None, initial_leds=None):
    # Both TCA8418 buses feed the same app event queue: grid pads use the
    # left bus; track columns 16/17 use the right bus.
    pad_x = [127, 232, 336, 440, 544, 649, 753, 857, 961, 1065,
             1170, 1274, 1373, 1477, 1581, 1685, 1790, 1894, 1998, 2102]
    pad_y = [758, 862, 966, 1071, 1178, 1282, 1386, 1490]

    def press(row, col, down):
        pointer(proc, round((pad_x[col] + 42) * 2 / 3),
                round((pad_y[row] + 41) * 2 / 3))
        reply(proc, {"execute": "input-send-event", "arguments": {"events": [
            {"type": "btn", "data": {"button": "left", "down": down}}
        ]}})

    def await_value(address, count, expected, label):
        deadline = time.monotonic() + 3.0
        while memory(proc, address, count) != expected:
            if time.monotonic() >= deadline:
                raise RuntimeError(f"{machine}: {label} did not reach {expected.hex()}")
            time.sleep(.05)

    # Enter MIX from the right bus, then toggle track 1 mute from the left
    # grid. This verifies an app-visible result rather than only a FIFO read.
    press(5, 19, True)
    await_value(mode_addr, 4, (3).to_bytes(4, "little"), "MIX mode")
    if led_path is not None:
        deadline = time.monotonic() + 3.0
        while led_frame(led_path, machine) == initial_leds:
            if time.monotonic() >= deadline:
                raise RuntimeError(f"{machine}: MIX mode left LEDs unchanged")
            time.sleep(.05)
    press(5, 19, False)
    press(0, 0, True)
    deadline = time.monotonic() + 3.0
    while not memory(proc, status_addr, 40).startswith(b"MUTE T01 "):
        if time.monotonic() >= deadline:
            raise RuntimeError(f"{machine}: left grid pad did not toggle mute")
        time.sleep(.05)
    first_mute = memory(proc, status_addr, 40).split(b"\0", 1)[0]
    press(0, 0, False)
    press(0, 0, True)
    deadline = time.monotonic() + 3.0
    while memory(proc, status_addr, 40).split(b"\0", 1)[0] == first_mute:
        if time.monotonic() >= deadline:
            raise RuntimeError(f"{machine}: second grid tap did not restore mute")
        time.sleep(.05)
    press(0, 0, False)
    press(0, 19, True)  # Restore STEP mode for the project playback check.
    await_value(mode_addr, 4, bytes(4), "STEP mode")
    press(0, 19, False)
    for row, col, track in ((1, 16, 1), (0, 17, 8), (0, 16, 0)):
        press(row, col, True)
        await_value(track_addr, 4, track.to_bytes(4, "little"),
                    f"right keypad track {track + 1}")
        press(row, col, False)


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
    stack = int.from_bytes(args.image.read_bytes()[:4], "little")
    if stack != 0x20040000:
        raise RuntimeError(f"{args.machine}: FlexRAM DTCM stack top {stack:#x}")
    status_addr = symbol_address(args.nm, elf,
                                 r"^([0-9a-f]+) 00000028 B g_status$")
    stable_addr = symbol_address(args.nm, elf,
                                 r"^([0-9a-f]+) 0000000c b stable$")
    knob_addr = symbol_address(args.nm, elf,
                               r"^([0-9a-f]+) 0000001e b raw_a$")
    mode_addr = symbol_address(args.nm, elf,
                               r"^([0-9a-f]+) [0-9a-f]+ B g_u1$")
    track_addr = symbol_address(args.nm, elf,
                                r"^([0-9a-f]+) 00000004 B g_track$")
    encoder_addr = symbol_address(args.nm, elf,
                                  r"^([0-9a-f]+) 00000004 b click_count$")
    playing_addr = symbol_address(args.nm, elf,
                                  r"^([0-9a-f]+) 00000004 B g_playing$")
    usb_configured_addr = symbol_address(args.nm, elf,
                                         r"^([0-9a-f]+) 00000001 b configured$")
    track_volume_addr = symbol_address(args.nm, elf,
                                       r"^([0-9a-f]+) 00000040 B g_u1_trk_base_vol$")
    period_addr = symbol_address(args.nm, elf,
                                 r"^([0-9a-f]+) 00000004 B g_audio_period_cycles$")
    callbacks_addr = symbol_address(args.nm, elf,
                                    r"^([0-9a-f]+) 00000004 B hal_audio_cb_count$")
    underruns_addr = symbol_address(args.nm, elf,
                                    r"^([0-9a-f]+) 00000004 B hal_audio_underruns$")
    cb_max_addr = symbol_address(args.nm, elf,
                                 r"^([0-9a-f]+) 00000004 B hal_audio_cb_cycles_max$")
    isr_max_addr = symbol_address(args.nm, elf,
                                  r"^([0-9a-f]+) 00000004 B hal_audio_isr_cycles_max$")
    guard_count_addr = symbol_address(args.nm, elf,
                                      r"^([0-9a-f]+) 00000004 b g_guard_count$")
    log = args.image.with_suffix(".integration.log").resolve()
    recording = args.image.with_suffix(".integration.wav").resolve()
    led_prefix = args.image.with_suffix(".integration-led").resolve()
    led_path = Path(f"{led_prefix}.latest.pled")
    # AF_UNIX paths are short on macOS; extracted package paths can exceed
    # that limit. Keep sockets on the durable, ignored build volume.
    image_key = hashlib.sha256(str(args.image.resolve()).encode()).hexdigest()[:8]
    socket_path = Path(__file__).resolve().parents[1] / "build" / \
                  f"{args.machine}-{image_key}.sock"
    socket_path.parent.mkdir(parents=True, exist_ok=True)
    socket_path.unlink(missing_ok=True)
    recording.unlink(missing_ok=True)
    led_path.unlink(missing_ok=True)
    command = [str(args.qemu.resolve()), "-M", f"{args.machine},audiodev=play",
               "-audiodev", f"wav,id=play,path={recording}",
               "-display", "none", "-monitor", "none",
               "-chardev", f"socket,id=midi,path={socket_path},server=on,wait=off",
               "-serial", "null", "-serial", "chardev:midi",
               "-qmp", "stdio", "-kernel", str(args.image.resolve()),
               "-drive", f"if=sd,format=raw,file={args.sd_card.resolve()},snapshot=on",
               "-d", "unimp", "-D", str(log)]
    # The LED snapshot shares PlayEmu's prefix with EVE captures. Suppress
    # disk writes for EVE frames here; the display swap log is checked below.
    proc = subprocess.Popen(command, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True,
                            env=dict(os.environ, PLAY_BOOTLOADER_CLOCKS="1",
                                     PLAY_EVE_SNAPSHOT=str(led_prefix),
                                     PLAY_EVE_SNAPSHOT_MAX="0"))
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
        deadline = time.monotonic() + 8.0
        status = b""
        while time.monotonic() < deadline:
            status = memory(proc, status_addr, 40).split(b"\0", 1)[0]
            if status == b"RESUMED COMPOSER.SYN":
                break
            time.sleep(0.1)
        else:
            raise RuntimeError(f"{args.machine}: project status {status!r}")
        initial_leds = led_frame(led_path, args.machine)
        bank_cfg = int.from_bytes(memory(proc, 0x400ac044, 4), "little")
        bank_sel = int.from_bytes(memory(proc, 0x400ac040, 4), "little")
        if bank_cfg != 0xaaaaff55 or not bank_sel & 4:
            raise RuntimeError(f"{args.machine}: FlexRAM setup "
                               f"GPR17={bank_cfg:#x} GPR16={bank_sel:#x}")
        usb_deadline = time.monotonic() + 10.0
        while not memory(proc, usb_configured_addr, 1)[0]:
            if time.monotonic() >= usb_deadline:
                usb = 0x402e0000
                offsets = (0x140, 0x144, 0x154, 0x158, 0x1a8,
                           0x1ac, 0x1b0, 0x1bc, 0x1c0)
                registers = " ".join(
                    f"{offset:03x}={u32(proc, usb + offset):08x}"
                    for offset in offsets)
                raise RuntimeError(f"{args.machine}: USB MIDI did not enumerate; "
                                   f"USB1 {registers}; log {log}")
            time.sleep(.1)
        midi_socket.sendall(bytes.fromhex("0b b0 07 00"))
        cc_deadline = time.monotonic() + 4.0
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
            raise RuntimeError(f"{args.machine}: USB CC7 volume "
                               f"{volume_zero} -> {volume_full}")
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
        check_pads(proc, mode_addr, status_addr, track_addr, args.machine,
                   led_path, initial_leds)
        check_knobs(proc, knob_addr, args.machine)
        pointer(proc, 117, 410)
        before = int.from_bytes(memory(proc, encoder_addr, 4), "little",
                                signed=True)
        wheel(proc)
        time.sleep(0.5)
        after = int.from_bytes(memory(proc, encoder_addr, 4), "little",
                               signed=True)
        if after != before + 1:
            raise RuntimeError(f"{args.machine}: encoder count {before} -> {after}")
        # Moth's transport key is the middle button below the screen.
        pointer(proc, 340, 410)
        for down in (True, False):
            reply(proc, {"execute": "input-send-event", "arguments": {"events": [
                {"type": "btn", "data": {"button": "left", "down": down}}
            ]}})
            time.sleep(.3)
        time.sleep(4)
        playing = int.from_bytes(memory(proc, playing_addr, 4), "little")
        if playing != 1:
            raise RuntimeError(f"{args.machine}: Play key did not start transport")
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
            raise RuntimeError(f"{args.machine}: USB transport/clock output missing")
        period_cycles = u32(proc, period_addr)
        callback_count = u32(proc, callbacks_addr)
        underruns = u32(proc, underruns_addr)
        callback_max = u32(proc, cb_max_addr)
        isr_max = u32(proc, isr_max_addr)
        guard_cuts = u32(proc, guard_count_addr)
        if not 1500000 <= period_cycles <= 2000000 or callback_count < 256:
            raise RuntimeError(f"{args.machine}: invalid audio timing "
                               f"period={period_cycles} callbacks={callback_count}")
        if underruns:
            raise RuntimeError(f"{args.machine}: {underruns} SAI underruns")
        if not callback_max or isr_max < callback_max or isr_max >= period_cycles:
            raise RuntimeError(f"{args.machine}: QEMU audio deadline "
                               f"callback={callback_max} ISR={isr_max} "
                               f"period={period_cycles}")
        for down in (True, False):
            reply(proc, {"execute": "input-send-event", "arguments": {"events": [
                {"type": "btn", "data": {"button": "left", "down": down}}
            ]}})
            time.sleep(.3)
        stop_deadline = time.monotonic() + 3.0
        while int.from_bytes(memory(proc, playing_addr, 4), "little") != 0:
            if time.monotonic() >= stop_deadline:
                raise RuntimeError(f"{args.machine}: Play key did not stop transport")
            time.sleep(.1)
        packets = bytearray()
        midi_deadline = time.monotonic() + 1.0
        while time.monotonic() < midi_deadline:
            try:
                packets.extend(midi_socket.recv(4096))
            except socket.timeout:
                pass
        if bytes.fromhex("0f fc 00 00") not in packets:
            raise RuntimeError(f"{args.machine}: USB Stop output missing")
    finally:
        if midi_socket is not None:
            midi_socket.close()
        proc.terminate()
        proc.communicate(timeout=3)
        socket_path.unlink(missing_ok=True)
    output = log.read_text(errors="replace")
    if output.count("display swap") < 2 or output.count("DMA0 half interrupt") < 2:
        raise RuntimeError(f"{args.machine}: missing display/audio activity; {log}")
    with wave.open(str(recording)) as wav:
        pcm = array.array("h")
        pcm.frombytes(wav.readframes(wav.getnframes()))
        if (wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) != \
                (2, 2, 44100) or max(map(abs, pcm), default=0) < 1000:
            raise RuntimeError(f"{args.machine}: loaded project produced no audible PCM")
        tail = pcm[-wav.getframerate() * wav.getnchannels() // 2:]
        if max(map(abs, tail), default=0) >= 100:
            raise RuntimeError(f"{args.machine}: audio remained active after Stop")
    print(f"{args.machine}: project, controls, LEDs, USB MIDI, display and audible PCM passed")
    print(f"{args.machine}: QEMU audio period={period_cycles} cycles, "
          f"callbacks={callback_count}, callback max={callback_max}, "
          f"ISR max={isr_max}, guard cuts={guard_cuts}, underruns={underruns}")


if __name__ == "__main__":
    main()
