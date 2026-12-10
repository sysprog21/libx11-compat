#!/usr/bin/env python3
"""Unit tests for scripts/assert-image-content.py (--region, BMP row order)."""

from __future__ import annotations

import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts" / "assert-image-content.py"
W, H = 64, 64


def write_bmp(path: Path, top_down_rows: list[bytes], bottom_up: bool) -> None:
    """24bpp BMP from rows given top to bottom (each W*3 bytes, B,G,R)."""
    rows = top_down_rows[::-1] if bottom_up else top_down_rows
    pixels = b"".join(rows)  # W*3 = 192 is already 4-byte aligned
    header = b"BM" + struct.pack("<IHHI", 54 + len(pixels), 0, 0, 54)
    info = struct.pack(
        "<IiiHHIIiiII", 40, W, H if bottom_up else -H, 1, 24, 0, len(pixels), 0, 0, 0, 0
    )
    path.write_bytes(header + info + pixels)


def quadrant_image(path: Path, bottom_up: bool) -> None:
    """Top-left 32x32 is red; everything else black."""
    red, black = b"\x00\x00\xff", b"\x00\x00\x00"
    rows = [(red * 32 + black * 32) if y < 32 else black * W for y in range(H)]
    write_bmp(path, rows, bottom_up)


def run(image: Path, *extra: str) -> int:
    proc = subprocess.run(
        [sys.executable, "-I", str(SCRIPT), str(image), "0.05", *extra],
        capture_output=True,
        text=True,
    )
    return proc.returncode


def main() -> None:
    with tempfile.TemporaryDirectory() as temporary:
        for bottom_up in (True, False):
            img = Path(temporary) / f"quad-{bottom_up}.bmp"
            quadrant_image(img, bottom_up)
            tag = "bottom-up" if bottom_up else "top-down"

            # Whole image: red quadrant is 25% foreground.
            assert run(img) == 0, f"{tag}: whole image"
            # The red quadrant, addressed top-left origin, in either row order.
            # Uniform red is a single color, so the region reads as blank.
            assert run(img, "--region", "0,0,32,32") != 0, f"{tag}: flat red"
            # Straddling the red/black boundary has foreground content.
            assert run(img, "--region", "16,16,32,32") == 0, f"{tag}: straddle"
            # The top 16 rows are red then black columns: foreground only when
            # row order is honored (the bottom 16 rows would be flat black).
            assert run(img, "--region", "0,0,64,16") == 0, f"{tag}: top rows"
            assert run(img, "--region", "0,48,64,16") != 0, f"{tag}: bottom rows"
            # The black bottom-right quadrant is blank.
            assert run(img, "--region", "32,32,32,32") != 0, f"{tag}: blank"
            # A negative origin clips to columns 0..19 only (flat red); the far
            # edge comes from the original origin, so the black columns at
            # x >= 32 must stay outside the region.
            assert run(img, "--region", "-20,0,40,32") != 0, f"{tag}: neg origin"
            # An oversized region is clamped to the image.
            assert run(img, "--region", "0,0,500,500") == 0, f"{tag}: oversize"
            # A region wholly outside, and malformed ones, are rejected.
            assert run(img, "--region", "100,100,10,10") != 0, f"{tag}: outside"
            assert run(img, "--region", "0,0,0,10") != 0, f"{tag}: empty"
            assert run(img, "--region", "1,2,3") != 0, f"{tag}: short"
            assert run(img, "--region", "a,b,c,d") != 0, f"{tag}: nonnumeric"
    print("test-assert-image-content: ok")


if __name__ == "__main__":
    main()
