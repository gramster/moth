#!/usr/bin/env python3
"""Drive the Play board from the PC (composer SOAK build).

Commands go over EP0 vendor request 0x4E (sdk/libplay/include/hal_debug.h),
the control channel the flash tool's read-back also uses; the board's USB-MIDI
input does not receive today (BUG_HUNT 42).  Telemetry and log lines come back
over USB-MIDI SysEx (apps/composer/core/usb_syslog.c), which works.

Needs pyusb: run with the Play MCP server's Python or build/flashenv/bin/python.

    from board_link import Board
    b = Board()
    b.pad(1, 19)          # SOUND page (row, col 0-based)
    b.knob(3, +5)
    b.note(60, 100, 0.3)
    print(b.crc())        # {'proj': ..., 'tracks': [...16]}
"""
from __future__ import annotations

import re
import select
import sys
import time
from pathlib import Path

import usb.core

sys.path.insert(0, str(Path(__file__).resolve().parent))
import hil_usb as U  # noqa: E402

APP_VID, APP_PID = 0x1209, 0x0002
TEXT = {"PING": 1, "PLAY": 2, "STOP": 3, "STATS": 4, "CRC": 5, "MX": 6, "UPD": 7}


class Board:
    def __init__(self, midi_port: str | None = None):
        self.dev = usb.core.find(idVendor=APP_VID, idProduct=APP_PID)
        if self.dev is None:
            raise RuntimeError("board app (1209:0002) not on USB")
        port = midi_port or U.detect_port()
        self.midi_stream = U.MidiStream(port)
        self.buf = bytearray()
        self.lines: list[tuple[float, int, str]] = []
        self.stat: dict[str, int] = {}
        self.soak: dict[str, int] = {}

    # ---------------------------------------------------------- commands --
    def inject(self, kind: int, a: int = 0, b: int = 0) -> bool:
        for _ in range(50):
            r = self.dev.ctrl_transfer(0xC0, 0x4E, (kind & 0xFF) | ((a & 0xFF) << 8),
                                       b & 0xFFFF, 4, timeout=500)
            if r[0]:
                return True
            time.sleep(0.01)          # ring full: the main loop drains it
        raise RuntimeError("board did not accept command kind %d" % kind)

    def pad(self, row: int, col: int, hold: float = 0.06):
        pid = row * 20 + col
        self.inject(1, pid)
        time.sleep(hold)
        self.inject(2, pid)

    def pad_down(self, row: int, col: int):
        self.inject(1, row * 20 + col)

    def pad_up(self, row: int, col: int):
        self.inject(2, row * 20 + col)

    def button(self, ch: int, hold: float = 0.06):
        self.inject(3, ch)
        time.sleep(hold)
        self.inject(4, ch)

    def shift(self, on: bool):
        self.inject(3 if on else 4, 10)

    def knob(self, k: int, detents: int):
        self.inject(5, k, detents)

    def enc(self, detents: int):
        self.inject(6, 0, detents)

    def midi(self, status: int, d1: int, d2: int = 0):
        self.inject(7, status, (d1 & 0x7F) | ((d2 & 0x7F) << 8))

    def note(self, note: int, vel: int = 100, length: float | None = None,
             ch: int = 0):
        self.midi(0x90 | ch, note, vel)
        if length is not None:
            time.sleep(length)
            self.midi(0x80 | ch, note, 0)

    def text(self, cmd: str):
        self.inject(9, TEXT[cmd])

    # ---------------------------------------------------- SOAK read-back --
    def ui(self, timeout: float = 2.0) -> dict | None:
        """UI state: mode/page/track/overlay/shift/play/step-lock/brush."""
        start = len(self.lines)
        self.inject(14)
        end = time.time() + timeout
        keys = ("mode", "page", "track", "overlay", "shift", "play", "zoom",
                "rate", "steps", "sel_lane", "sel_step", "brush_note",
                "brush_vel", "brush_len", "engine", "chosen")
        while time.time() < end:
            self.pump(0.05)
            for _, _, t in self.lines[start:]:
                if t.startswith("UI "):
                    vals = [int(x) for x in t.split()[1:]]
                    return dict(zip(keys, vals))
        return None

    def knob_value(self, i: int, timeout: float = 2.0) -> tuple[int, str] | None:
        """Return (normalised 0..1000, exact value string) for one knob."""
        start = len(self.lines)
        self.inject(15, i)
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.05)
            for _, _, t in self.lines[start:]:
                if t.startswith("NK %d " % i):
                    parts = t.split(None, 3)
                    return int(parts[2]), (parts[3] if len(parts) > 3 else "")
        return None

    def clip(self, timeout: float = 3.0) -> dict | None:
        """Read the active clip's ON cells back from the STEP lane cache."""
        start = len(self.lines)
        self.inject(17)
        end = time.time() + timeout
        header = None
        cells = []
        while time.time() < end:
            self.pump(0.05)
            for _, _, t in self.lines[start:]:
                if t.startswith("CLIP "):
                    header = [int(x) for x in t.split()[1:]]
                elif t.startswith("C "):
                    p = t.split()
                    cells.append({"lane": int(p[1]), "step": int(p[2]),
                                  "note": int(p[3]), "vel": int(p[4]),
                                  "len": int(p[5]), "lock": int(p[6], 16)})
                elif t == "CE":
                    return {"header": header, "cells": cells}
        return None

    def ses(self, timeout: float = 3.0) -> dict | None:
        """Read the live session clip (what actually plays) for this track."""
        start = len(self.lines)
        self.inject(18)
        end = time.time() + timeout
        header = None
        cells = []
        while time.time() < end:
            self.pump(0.05)
            for _, _, t in self.lines[start:]:
                if t.startswith("SES "):
                    header = [int(x) for x in t.split()[1:]]
                elif t.startswith("S "):
                    p = t.split()
                    cells.append({"lane": int(p[1]), "step": int(p[2]),
                                  "note": int(p[3]), "vel": int(p[4]),
                                  "len": int(p[5])})
                elif t == "SE":
                    return {"header": header, "cells": cells}
        return None

    def sesn(self, timeout: float = 2.0) -> dict | None:
        """One-line live-clip summary: track, col, steps, ON count, hash."""
        start = len(self.lines)
        self.inject(22)
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.05)
            for _, _, t in self.lines[start:]:
                if t.startswith("SESN "):
                    p = t.split()
                    return {"track": int(p[1]), "col": int(p[2]),
                            "steps": int(p[3]), "n": int(p[4]),
                            "hash": p[5]}
        return None

    def ls(self, timeout: float = 3.0) -> list | None:
        """List root swap/backup/autosave files and a total count."""
        start = len(self.lines)
        self.inject(23)
        end = time.time() + timeout
        files = []
        while time.time() < end:
            self.pump(0.05)
            for _, _, t in self.lines[start:]:
                if t.startswith("F "):
                    p = t.split()
                    files.append({"name": p[1], "size": int(p[2])})
                elif t.startswith("LS rc="):
                    return files
        return None

    def swapu(self, timeout: float = 15.0) -> str | None:
        """Restore the pre-load project snapshot (project undo)."""
        start = len(self.lines)
        self.inject(24)
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.1)
            for _, _, t in self.lines[start:]:
                if t.startswith("SWAPU "):
                    return t
        return None

    def sdrm(self, timeout: float = 10.0) -> str | None:
        """Reinitialize the SD card and remount the FAT."""
        start = len(self.lines)
        self.inject(26)
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.1)
            for _, _, t in self.lines[start:]:
                if t.startswith("SDRM "):
                    return t
        return None

    def sync(self, timeout: float = 5.0) -> bool:
        """Copy the active STEP pattern into the live session clip."""
        start = len(self.lines)
        self.inject(19)
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.05)
            for _, _, t in self.lines[start:]:
                if t == "SYNC OK":
                    return True
                if t == "SYNC FAIL":
                    return False
        return False

    def pat(self, timeout: float = 3.0) -> list | None:
        """Dump the used session patterns and their clip columns."""
        start = len(self.lines)
        self.inject(20)
        end = time.time() + timeout
        pats = []
        while time.time() < end:
            self.pump(0.05)
            for _, _, t in self.lines[start:]:
                if t.startswith("P "):
                    p = t.split()
                    pats.append({"idx": int(p[1]),
                                 "clips": [int(x) for x in p[2:]]})
                elif t == "PE":
                    return pats
        return None

    def slots(self, timeout: float = 3.0) -> list | None:
        """Dump the used song slots."""
        start = len(self.lines)
        self.inject(21)
        end = time.time() + timeout
        slots = []
        while time.time() < end:
            self.pump(0.05)
            for _, _, t in self.lines[start:]:
                if t.startswith("L "):
                    p = t.split()
                    slots.append({"idx": int(p[1]), "pat": int(p[2]),
                                  "reps": int(p[3])})
                elif t == "LE":
                    return slots
        return None

    def put_file_ep0(self, local: str, name: str,
                     timeout: float = 1800.0) -> str | None:
        """Binary-safe slow upload over EP0 (3 bytes per vendor request).

        The EP2 path drops zero data bytes, so it cannot carry a .PS2 file.
        This path writes exactly the declared bytes and reports the board
        CRC; ~1 KB/s, so it is only for project files.
        """
        data = open(local, "rb").read()
        n = len(data)
        self.inject(10, (n >> 16) & 0xFF, n & 0xFFFF)
        for ch in name.encode():
            self.inject(11, ch, 0)
        self.inject(11, 0, 0)
        for i in range(0, n, 3):
            c = data[i:i + 3].ljust(3, b"\0")
            self.inject(12, c[0], c[1] | (c[2] << 8))
            if (i // 3) % 8192 == 0:
                self.pump(0.0)
            if (i // 3) % 256 == 0:
                time.sleep(0.001)
        self.inject(13, 0, 0)
        return self.wait_line(r"PUT ", timeout)

    def put_file_bulk_wait(self, local: str, name: str, chunk: int = 48,
                           timeout: float = 600.0) -> str | None:
        """Stop-and-wait ASCII upload over EP2.

        The EP2 path has one shared 64-byte RX buffer; bursts lose packets.
        Send one USB-MIDI packet, wait for the board's byte count to advance,
        then send the next.  ASCII only (zero data bytes are dropped by the
        USB-MIDI parser); PPF hex files qualify.
        """
        start = len(self.lines)
        data = open(local, "rb").read()
        n = len(data)
        self.inject(10, (n >> 16) & 0xFF, n & 0xFFFF)
        for ch in name.encode():
            self.inject(11, ch, 0)
        self.inject(11, 0, 0)
        if not self.wait_line(r"BULK READY", 5.0):
            raise RuntimeError("bulk upload not ready")
        sent = 0
        t0 = time.time()
        while sent < n:
            real = data[sent:min(n, sent + chunk)]
            pad = (-len(real)) % 3
            part = real + b"\n" * pad
            pkt = b"".join(bytes([3, part[i], part[i + 1], part[i + 2]])
                           for i in range(0, len(part), 3))
            self.dev.write(0x02, pkt, timeout=1000)
            target = min(n, sent + len(real))
            deadline = time.time() + 5.0
            st = None
            while time.time() < deadline:
                st = self.bulk_status(timeout=0.4)
                if st and st.get("got", 0) >= target:
                    break
                if st and st.get("drop", 0):
                    raise RuntimeError("bulk ring dropped at %d" % st.get("got", -1))
                if st and st.get("st", 0) < 0:
                    raise RuntimeError("bulk write failed at %d" % st.get("got", -1))
                time.sleep(0.002)
            if not st or st.get("got", 0) < target:
                raise RuntimeError("bulk stalled at %d/%d" % (sent, n))
            sent = target
            if time.time() - t0 > timeout:
                raise RuntimeError("bulk timeout at %d/%d" % (sent, n))
        self.inject(13, 0, 0)
        return self.wait_line(r"PUT ", 30.0)

    def put_file_bulk_dup(self, local: str, name: str, chunk: int = 48,
                          check: int = 32, timeout: float = 900.0) -> str | None:
        """Fast ASCII upload over EP2 using the duplicate-packet workaround.

        The EP2 RX path accepts one of every two back-to-back 64-byte
        packets (the other is silently dropped).  Sending each packet twice
        makes the accepted stream contiguous; `got` is checked every `check`
        chunks so a phase flip (both accepted / both dropped) aborts instead
        of writing a corrupt file.
        """
        start = len(self.lines)
        data = open(local, "rb").read()
        n = len(data)
        self.inject(10, (n >> 16) & 0xFF, n & 0xFFFF)
        for ch in name.encode():
            self.inject(11, ch, 0)
        self.inject(11, 0, 0)
        if not self.wait_line(r"BULK READY", 5.0):
            raise RuntimeError("bulk upload not ready")
        sent = 0
        pending = 0
        t0 = time.time()
        while sent < n:
            real = data[sent:min(n, sent + chunk)]
            part = real + b"\n" * ((-len(real)) % 3)
            pkt = b"".join(bytes([3, part[i], part[i + 1], part[i + 2]])
                           for i in range(0, len(part), 3))
            self.dev.write(0x02, pkt, timeout=1000)
            time.sleep(0.001)
            self.dev.write(0x02, pkt, timeout=1000)
            time.sleep(0.001)
            sent += len(real)
            pending += len(real)
            if pending >= check * chunk or sent >= n:
                target = sent
                deadline = time.time() + 10.0
                st = None
                while time.time() < deadline:
                    st = self.bulk_status(timeout=0.4)
                    if st and st.get("got", 0) >= target:
                        break
                    if st and st.get("drop", 0):
                        raise RuntimeError("bulk ring dropped at %d" % st.get("got", -1))
                    if st and st.get("st", 0) < 0:
                        raise RuntimeError("bulk write failed at %d" % st.get("got", -1))
                    time.sleep(0.002)
                got = st.get("got", -1) if st else -1
                if got != target:
                    raise RuntimeError("bulk count %d != %d" % (got, target))
                pending = 0
            if time.time() - t0 > timeout:
                raise RuntimeError("bulk timeout at %d/%d" % (sent, n))
        self.inject(13, 0, 0)
        return self.wait_line(r"PUT ", 30.0)

    def bulk_status(self, timeout: float = 2.0) -> dict | None:
        start = len(self.lines)
        self.inject(16)
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.05)
            for _, _, t in self.lines[start:]:
                if t.startswith("BK "):
                    out = {}
                    for k, v in re.findall(r"(\w+)=(-?\d+)", t):
                        out[k] = int(v)
                    return out
        return None

    def put_file_bulk(self, local: str, name: str, burst: int = 32,
                      timeout: float = 300.0) -> str | None:
        """Fast upload over the vendor OUT endpoint (SOAK builds with BULK).

        The EP2 path has one shared 64-byte RX buffer in libplay, so send a
        small burst and verify the board's `got` count between bursts.  If a
        packet was lost, resume from the byte count the board actually wrote.
        This is ASCII-safe; binary data containing 0x00 is not (the USB-MIDI
        parser drops zero data bytes).
        """
        start = len(self.lines)
        data = open(local, "rb").read()
        n = len(data)
        self.inject(10, (n >> 16) & 0xFF, n & 0xFFFF)
        for ch in name.encode():
            self.inject(11, ch, 0)
        self.inject(11, 0, 0)
        if not self.wait_line(r"BULK READY", 5.0):
            raise RuntimeError("bulk upload not ready")
        sent = 0
        idle = 0
        while sent < n:
            part = data[sent:min(n, sent + burst * 48)]
            for j in range(0, len(part), 48):
                c = part[j:j + 48].ljust(48, b"\0")
                pkt = b"".join(bytes([3, c[i], c[i + 1], c[i + 2]])
                               for i in range(0, 48, 3))
                self.dev.write(0x02, pkt, timeout=1000)
                time.sleep(0.002)
            target = sent + len(part)
            st = None
            for _ in range(10):
                st = self.bulk_status(timeout=0.4)
                if st is not None and st.get("got", 0) >= target:
                    break
                time.sleep(0.01)
            if st and st.get("drop", 0):
                raise RuntimeError("bulk ring dropped bytes")
            if st and st.get("st", 0) < 0:
                raise RuntimeError("bulk write failed at %d" % st.get("got", -1))
            got = st.get("got", sent) if st else sent
            if got > sent:
                sent = got
                idle = 0
            else:
                idle += 1
                if idle > 20:
                    raise RuntimeError("bulk upload stalled at %d/%d" % (sent, n))
        for _, _, t in self.lines[start:]:
            if re.search(r"PUT .* st=0", t):
                return t
        line = self.wait_line(r"PUT .* st=0", min(timeout, 10.0))
        if line is None:
            st = self.bulk_status(timeout=1.0)
            if st and st.get("got", 0) >= n:
                return "BULK got=%d (no PUT line)" % n
        return line

    # --------------------------------------------------------- telemetry --
    def pump(self, seconds: float = 0.0):
        end = time.time() + seconds
        while True:
            r, _, _ = select.select([self.midi_stream.reader], [], [],
                                    max(0.0, min(0.1, end - time.time())))
            if r:
                self.buf.extend(self.midi_stream.read())
                for kind, text in U.extract_sysex_frames(self.buf):
                    self.lines.append((time.time(), kind, text))
                    target = self.stat if kind == 0x02 else (
                        self.soak if text.startswith("SOAK ") else None)
                    if target is not None:
                        for k, v in re.findall(r"(\w+)=([0-9a-fA-F]+)", text):
                            try:
                                target[k] = int(v, 16 if k == "srs" else 10)
                            except ValueError:
                                pass
            if time.time() >= end:
                return

    def wait_line(self, pattern: str, timeout: float = 3.0) -> str | None:
        start = len(self.lines)
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.1)
            for _, _, t in self.lines[start:]:
                if re.search(pattern, t):
                    return t
        return None

    def crc(self, timeout: float = 4.0) -> dict | None:
        start = len(self.lines)
        self.text("CRC")
        end = time.time() + timeout
        out: dict = {"tracks": [None] * 16}
        while time.time() < end:
            self.pump(0.1)
            for _, _, t in self.lines[start:]:
                m = re.match(r"CRC proj=([0-9a-f]+)", t)
                if m:
                    out["proj"] = m.group(1)
                m = re.match(r"CRCT (\d+) (\w+) (\w+) (\w+) (\w+)", t)
                if m:
                    base = int(m.group(1))
                    for i in range(4):
                        out["tracks"][base + i] = m.group(2 + i)
            if "proj" in out and None not in out["tracks"]:
                return out
        return None


if __name__ == "__main__":
    b = Board()
    b.pump(1.0)
    b.text("PING")
    print("PING ->", b.wait_line("PONG"))
    b.pad(1, 19)
    b.pump(1.5)
    print("mode after SOUND pad:", b.stat.get("mode"))
    b.pad(0, 19)
    print("CRC:", b.crc())


def put_file(b: "Board", local: str, name: str) -> str | None:
    """Write a local file to the SD card root over EP0 (SOAK firmware only)."""
    import zlib
    data = open(local, "rb").read()
    n = len(data)
    b.inject(10, (n >> 16) & 0xFF, n & 0xFFFF)
    for ch in name.encode():
        b.inject(11, ch, 0)
    b.inject(11, 0, 0)
    for i in range(0, n, 3):
        c = data[i:i + 3].ljust(3, b"\0")
        b.inject(12, c[0], c[1] | (c[2] << 8))
    b.inject(13, 0, 0)
    line = b.wait_line(r"PUT ", timeout=30.0)
    want = "%08x" % (zlib.crc32(data) & 0xFFFFFFFF)
    return "%s (want got=%d crc=%s)" % (line, n, want)
