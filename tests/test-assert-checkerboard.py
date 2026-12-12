#!/usr/bin/env python3
"""Unit tests for scripts/assert-checkerboard.py (the sharedtex gate).

Synthesizes sharedtex-like frames (gray clear, rotated 4x4-texel-cell checker
quad, bilinear blend at cell edges) at several sizes and rotations, then
checks that good frames pass and flat/wrong ones fail.
"""

from __future__ import annotations

import math
import random
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts" / "assert-checkerboard.py"
GRAY = (128, 128, 128)
C0, C1 = (200, 40, 120), (104, 72, 136)


def write_bmp(
    path: Path, w: int, h: int, fn, bottom_up: bool = True, bpp: int = 24
) -> None:
    step = bpp // 8
    stride = (w * step + 3) // 4 * 4
    rows = []
    for y in range(h):
        r = bytearray()
        for x in range(w):
            red, grn, blu = fn(x, y)
            r += bytes((blu, grn, red) + ((0,) if step == 4 else ()))
        r += b"\0" * (stride - len(r))
        rows.append(bytes(r))
    if bottom_up:
        rows.reverse()
    pixels = b"".join(rows)
    head = b"BM" + struct.pack("<IHHI", 54 + len(pixels), 0, 0, 54)
    info = struct.pack(
        "<IiiHHIIiiII",
        40,
        w,
        h if bottom_up else -h,
        1,
        bpp,
        0,
        len(pixels),
        0,
        0,
        0,
        0,
    )
    path.write_bytes(head + info + pixels)


def mix(a, b, t):
    return tuple(round(a[i] + (b[i] - a[i]) * t) for i in range(3))


def sharedtex(
    w: int, h: int, degrees: float, cells: int = 8, scale: float = 0.35, colors=(C0, C1)
):
    """Rotated quad with `cells` checker cells per side."""
    ang = math.radians(degrees)
    ca, sa = math.cos(ang), math.sin(ang)
    half = scale * h

    def fn(x, y):
        dx, dy = x - w / 2, y - h / 2
        u, v = dx * ca + dy * sa, -dx * sa + dy * ca
        if abs(u) > half or abs(v) > half:
            return GRAY
        cu = (u + half) / (2 * half) * cells
        cv = (v + half) / (2 * half) * cells
        # Distance to the nearest cell edge drives a soft blend.
        edge = min(abs(cu - round(cu)), abs(cv - round(cv)))
        cell = (int(cu) ^ int(cv)) & 1
        base, other = colors if cell else colors[::-1]
        return mix(base, other, 0.5 * max(0.0, 1 - edge / 0.15) * (edge < 0.15))

    return fn


def invoke(image: Path, *extra: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, "-I", str(SCRIPT), str(image), *extra],
        capture_output=True,
        text=True,
    )


def run(image: Path, *extra: str) -> bool:
    result = invoke(image, *extra)
    # A crash is not a rejection: only a clean nonzero exit counts.
    if "Traceback" in result.stderr:
        raise AssertionError(result.stderr)
    return result.returncode == 0


def main() -> None:
    rng = random.Random(1)
    with tempfile.TemporaryDirectory() as temporary:
        tmp = Path(temporary)
        n = 0

        def case(name, w, h, fn, expect, bottom_up=True, bpp=24):
            nonlocal n
            n += 1
            img = tmp / f"{n}.bmp"
            write_bmp(img, w, h, fn, bottom_up, bpp)
            assert (
                run(img) == expect
            ), f"{name}: expected {'pass' if expect else 'fail'}"

        # Positives: any rotation, 1x / 2x (HiDPI) / non-square, either row order.
        for deg in (0, 17, 45, 73):
            case(f"checker {deg}deg 300", 300, 300, sharedtex(300, 300, deg), True)
            case(
                f"checker full-height {deg}deg",
                300,
                300,
                sharedtex(300, 300, deg, scale=0.5),
                True,
            )
        case("checker HiDPI 600", 600, 600, sharedtex(600, 600, 30), True)
        case("checker 400x240", 400, 240, sharedtex(400, 240, 10), True)
        case("checker top-down", 300, 300, sharedtex(300, 300, 20), True, False)

        # Odd sizes (row padding), 32bpp, and varied libc-random color pairs,
        # including colors on 16-level quantization bin edges and with dither.
        case("checker odd 301x299", 301, 299, sharedtex(301, 299, 33), True)
        case(
            "checker odd 257x255 top-down",
            257,
            255,
            sharedtex(257, 255, 5),
            True,
            False,
        )
        case("checker 32bpp", 300, 300, sharedtex(300, 300, 22), True, True, 32)
        case("checker 32bpp odd", 303, 301, sharedtex(303, 301, 61), True, False, 32)
        pairs = [
            ((255, 0, 0), (0, 0, 255)),
            ((16, 16, 16), (240, 240, 240)),
            ((15, 31, 47), (143, 159, 175)),
            ((250, 250, 10), (10, 250, 250)),
            ((90, 60, 30), (50, 100, 150)),
            ((0, 0, 0), (60, 20, 20)),
        ]
        for c0, c1 in pairs:
            case(
                f"checker colors {c0}/{c1}",
                300,
                300,
                sharedtex(300, 300, 12, colors=(c0, c1)),
                True,
            )
        base = sharedtex(300, 300, 40, colors=((15, 31, 47), (143, 159, 175)))
        case(
            "checker dithered on bin edges",
            300,
            300,
            lambda x, y: tuple(
                min(255, max(0, v + rng.randrange(-2, 3))) for v in base(x, y)
            ),
            True,
        )

        # Negatives.
        case(
            "diagonal stripes 45",
            300,
            300,
            lambda x, y: C0 if ((x + y) // 36) & 1 else C1,
            False,
        )
        case(
            "diagonal stripes 135",
            300,
            300,
            lambda x, y: C0 if ((x - y + 600) // 36) & 1 else C1,
            False,
        )
        case(
            "shallow diagonal stripes",
            300,
            300,
            lambda x, y: C0 if ((3 * x + y) // 90) & 1 else C1,
            False,
        )
        case(
            "small checker 2x2 cells",
            300,
            300,
            lambda x, y: C0 if ((x // 60) ^ (y // 60)) & 1 else C1,
            False,
        )
        case(
            "small checker ~3 cells 32bpp",
            300,
            300,
            lambda x, y: C0 if ((x // 55) ^ (y // 55)) & 1 else C1,
            False,
            True,
            32,
        )
        case("all gray", 300, 300, lambda x, y: GRAY, False)
        case(
            "flat texture color",
            300,
            300,
            lambda x, y: C0 if abs(x - 150) < 105 and abs(y - 150) < 105 else GRAY,
            False,
        )
        case(
            "gray quad border only",
            300,
            300,
            lambda x, y: C0 if (abs(x - 150) > 100 and abs(x - 150) < 110) else GRAY,
            False,
        )
        case(
            "vertical stripes",
            300,
            300,
            lambda x, y: C0 if (x // 26) & 1 else C1,
            False,
        )
        case(
            "horizontal stripes",
            300,
            300,
            lambda x, y: C0 if (y // 26) & 1 else C1,
            False,
        )
        case("two flat halves", 300, 300, lambda x, y: C0 if x < 150 else C1, False)
        case(
            "near-identical colors",
            300,
            300,
            lambda x, y: (
                C0 if ((x // 26) ^ (y // 26)) & 1 else (C0[0] + 8, C0[1], C0[2])
            ),
            False,
        )
        noise = {}
        case(
            "per-pixel noise",
            300,
            300,
            lambda x, y: noise.setdefault(
                (x, y), tuple(rng.randrange(256) for _ in range(3))
            ),
            False,
        )
        case(
            "two-color noise",
            300,
            300,
            lambda x, y: C0 if rng.random() < 0.5 else C1,
            False,
        )
        case(
            "third color in cells",
            300,
            300,
            lambda x, y: (C0, C1, (30, 200, 30))[((x // 26) + 2 * (y // 26)) % 3],
            False,
        )
        case(
            "checker tiny on gray",
            300,
            300,
            lambda x, y: C0 if abs(x - 150) < 6 and abs(y - 150) < 6 else GRAY,
            False,
        )

        # Malformed BMP files must fail cleanly (nonzero, no traceback).
        good = (tmp / "1.bmp").read_bytes()

        def bad(name, data):
            path = tmp / f"bad-{name}.bmp"
            path.write_bytes(data)
            proc = invoke(path)
            assert proc.returncode != 0, f"{name}: accepted"
            assert "Traceback" not in proc.stderr, f"{name}: traceback"

        bad("empty", b"")
        bad("magic only", b"BM")
        bad("short header", good[:30])
        bad("truncated pixels", good[: len(good) // 2])
        bad("one byte short", good[:-1])
        bad("zero width", good[:18] + struct.pack("<i", 0) + good[22:])
        bad("negative width", good[:18] + struct.pack("<i", -5) + good[22:])
        bad("huge height", good[:22] + struct.pack("<i", 1 << 30) + good[26:])
        bad("8bpp", good[:28] + struct.pack("<H", 8) + good[30:])
        bad("RLE compression", good[:30] + struct.pack("<I", 1) + good[34:])
        bad("bad dib size", good[:14] + struct.pack("<I", 12) + good[18:])
        bad("offset inside header", good[:10] + struct.pack("<I", 20) + good[14:])
        bad("offset past eof", good[:10] + struct.pack("<I", len(good)) + good[14:])
        assert not run(tmp / "does-not-exist.bmp"), "missing file rejected"

        # CLI contract.
        img = tmp / "1.bmp"
        assert not run(img, "--fraction"), "missing --fraction value"
        assert not run(img, "--fraction", "2"), "fraction out of range"
        junk = tmp / "junk.bmp"
        junk.write_bytes(b"PNG not a bmp")
        assert not run(junk), "non-BMP rejected"
    print("test-assert-checkerboard: ok")


if __name__ == "__main__":
    main()
