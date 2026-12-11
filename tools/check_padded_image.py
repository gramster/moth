#!/usr/bin/env python3
"""Verify an independently extracted flash window against the linked app."""
import sys
from pathlib import Path


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit("usage: check_padded_image.py app.bin extracted.bin")
    app = Path(sys.argv[1]).read_bytes()
    extracted = Path(sys.argv[2]).read_bytes()
    if extracted[:len(app)] != app:
        raise SystemExit("extracted application differs from linked binary")
    if len(extracted) < len(app) or any(b != 0xff for b in extracted[len(app):]):
        raise SystemExit("extracted application has invalid erased-flash padding")
    print(f"application matches; {len(extracted) - len(app)} erased bytes")


if __name__ == "__main__":
    main()
