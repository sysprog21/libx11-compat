#!/usr/bin/env python3
"""Fail unless a screenshot's center shows a two-color checkerboard texture.

Built for the Mesa `sharedtex` demo gate: a rotating quad textured with a
checkerboard of two random colors, drawn on a gray clear. A generic "enough
non-background pixels" test also passes for noise or a wrong texture, so this
checks the checkerboard structure itself, with the standard library only.

Resolution independent: the analysed region is a centered square whose side is
a fraction of min(width, height) (default 0.4). At that size the square lies
inside the quad at any rotation, and the sample grid is a fixed count per axis,
so HiDPI/scaled snapshots are judged the same as 1x ones.

Checks, on a SAMPLES x SAMPLES grid over the region:
  1. The two dominant colors are clearly different (>= MIN_SEPARATION apart).
  2. >= MIN_ON_LINE of samples lie on the segment between them (pure colors
     or their linear-filter blend); a third color or noise fails.
  3. Each color covers >= MIN_SHARE of the samples (not one flat color).
  4. Rows AND columns alternate between the colors: at least MIN_CROSSINGS
     color changes in >= MIN_AXIS_FRACTION of lines, and the mean per line lies
     in [MIN_MEAN_CROSSINGS, MAX_CROSSINGS] (too few = a handful of big cells,
     too many = noise).
  5. No direction exists along which the pattern stays constant over long
     lags (diagonal stripes alternate on both axes but are not a checker).

Usage: assert-checkerboard.py <image.bmp> [--fraction F]
"""

import math
import struct
import sys

SAMPLES = 64
MIN_SEPARATION = 40.0  # Euclidean RGB distance between the two colors
LINE_TOLERANCE = 24.0  # max RGB distance from the A-B segment
MIN_ON_LINE = 0.85
MIN_SHARE = 0.20
MIN_BIN_SHARE = 0.02  # a bin must hold this much to count as a color
MIN_CROSSINGS = 2
MIN_AXIS_FRACTION = 0.6
MIN_MEAN_CROSSINGS = 2.5  # mean per line; 8 cells over the quad give ~3.5+
MAX_CROSSINGS = 0.2 * SAMPLES  # mean per line; a checker needs far fewer
STRIPE_AGREEMENT = 0.85  # same-class rate along a direction at every lag
STRIPE_LAGS = range(4, 33, 4)  # in samples
STRIPE_ANGLE_STEP = 3  # degrees


def load_bmp(path):
    try:
        with open(path, "rb") as handle:
            data = handle.read()
    except OSError as err:
        sys.exit(f"{path}: cannot read: {err.strerror or err}")
    if data[:2] != b"BM":
        sys.exit(f"{path}: not a BMP (got {data[:2]!r}); snapshot format changed?")
    if len(data) < 54:
        sys.exit(f"{path}: truncated BMP header ({len(data)} bytes)")
    offset = struct.unpack_from("<I", data, 10)[0]
    dib = struct.unpack_from("<I", data, 14)[0]
    width, raw_height = struct.unpack_from("<ii", data, 18)
    planes, bpp, compression = struct.unpack_from("<HHI", data, 26)
    height = abs(raw_height)
    if dib < 40 or 14 + dib > len(data):
        sys.exit(f"{path}: unsupported BMP header size {dib}")
    if bpp not in (24, 32) or width <= 0 or height <= 0 or planes != 1:
        sys.exit(f"{path}: unsupported BMP ({width}x{height} {bpp}bpp)")
    if compression == 3 and bpp == 32 and dib >= 52 and len(data) >= 14 + 52:
        masks = struct.unpack_from("<III", data, 54)
        if masks != (0x00FF0000, 0x0000FF00, 0x000000FF):
            sys.exit(f"{path}: unsupported BMP channel masks {masks}")
    elif compression != 0:
        sys.exit(f"{path}: unsupported BMP compression {compression}")
    if offset < 14 + dib:
        sys.exit(f"{path}: bad BMP pixel offset {offset}")
    step = bpp // 8
    stride = ((width * step + 3) // 4) * 4
    # The final row's padding may legitimately be absent.
    if offset + (height - 1) * stride + width * step > len(data):
        sys.exit(f"{path}: truncated BMP pixel data")

    def pixel(x, y):
        row = height - 1 - y if raw_height > 0 else y
        p = offset + row * stride + x * step
        return (data[p + 2], data[p + 1], data[p])

    return width, height, pixel


def is_striped(classes):
    """True if some direction keeps the pattern constant at every long lag."""
    n = len(classes)
    for deg in range(0, 180, STRIPE_ANGLE_STEP):
        dx, dy = math.cos(math.radians(deg)), math.sin(math.radians(deg))
        for lag in STRIPE_LAGS:
            same = total = 0
            sx, sy = round(dx * lag), round(dy * lag)
            for j in range(n):
                j2 = j + sy
                if not 0 <= j2 < n:
                    continue
                for i in range(n):
                    i2 = i + sx
                    if not 0 <= i2 < n:
                        continue
                    a, b = classes[j][i], classes[j2][i2]
                    if a in (0, 1) and b in (0, 1):
                        total += 1
                        same += a == b
            # A direction is ruled out once same-class agreement at a lag drops
            # below STRIPE_AGREEMENT.
            if total >= n and same / total < STRIPE_AGREEMENT:
                break
        else:
            return True
    return False


def analyse(width, height, pixel, fraction):
    """Return (ok, message) for the centered region of an image."""
    side = int(min(width, height) * fraction)
    if side < SAMPLES // 2:
        return False, f"image {width}x{height} too small to analyse"
    x0, y0 = (width - side) // 2, (height - side) // 2
    grid = [
        [
            pixel(x0 + (i * side) // SAMPLES, y0 + (j * side) // SAMPLES)
            for i in range(SAMPLES)
        ]
        for j in range(SAMPLES)
    ]

    # Dominant colors: among 16-level bins holding >= MIN_BIN_SHARE of the
    # samples, the farthest-apart pair, each refined to the mean of the samples
    # nearby. Linear filtering fills the span between the two pure colors with
    # blends, so the extremes (not the two biggest bins) are the real colors,
    # and a color sitting on a bin edge is not mistaken for two.
    counts = {}
    for row in grid:
        for p in row:
            q = (p[0] >> 4, p[1] >> 4, p[2] >> 4)
            counts[q] = counts.get(q, 0) + 1
    floor = MIN_BIN_SHARE * SAMPLES * SAMPLES
    popular = [tuple(v * 16 + 8 for v in q) for q, n in counts.items() if n >= floor]
    if not popular:
        return False, "no dominant colors in the center region (noise?)"

    def refine(c):
        near = [p for row in grid for p in row if math.dist(p, c) <= LINE_TOLERANCE]
        return tuple(sum(p[i] for p in near) / len(near) for i in range(3))

    a, b = max(
        ((u, v) for u in popular for v in popular),
        key=lambda uv: math.dist(*uv),
    )
    if a == b:
        return False, "center region is one flat color (nothing textured)"
    a, b = refine(a), refine(b)
    axis = [b[i] - a[i] for i in range(3)]
    length = math.sqrt(sum(v * v for v in axis))
    if length < MIN_SEPARATION:
        return (
            False,
            f"dominant colors {tuple(round(v) for v in a)}/{tuple(round(v) for v in b)} too close ({length:.0f})",
        )

    # Classify: 0 = near A, 1 = near B, None = blend, -1 = off the A-B line.
    classes = []
    on_line = 0
    share = [0, 0]
    for row in grid:
        out = []
        for p in row:
            rel = [p[i] - a[i] for i in range(3)]
            t = sum(rel[i] * axis[i] for i in range(3)) / (length * length)
            resid = math.sqrt(sum((rel[i] - t * axis[i]) ** 2 for i in range(3)))
            if resid > LINE_TOLERANCE or t < -0.2 or t > 1.2:
                out.append(-1)
                continue
            on_line += 1
            if t < 0.25:
                out.append(0)
                share[0] += 1
            elif t > 0.75:
                out.append(1)
                share[1] += 1
            else:
                out.append(None)
        classes.append(out)

    total = SAMPLES * SAMPLES
    if on_line / total < MIN_ON_LINE:
        return False, (
            f"only {on_line / total:.0%} of samples lie between the two "
            f"dominant colors (< {MIN_ON_LINE:.0%}): not a two-color texture"
        )
    if min(share) / total < MIN_SHARE:
        return False, (
            f"colors cover {share[0] / total:.0%}/{share[1] / total:.0%} "
            f"(each must be >= {MIN_SHARE:.0%}): not a checkerboard"
        )

    def crossings(line):
        last, n = None, 0
        for c in line:
            if c in (0, 1):
                if last is not None and c != last:
                    n += 1
                last = c
        return n

    rows = [crossings(r) for r in classes]
    cols = [crossings([classes[j][i] for j in range(SAMPLES)]) for i in range(SAMPLES)]
    for name, counts_ in (("rows", rows), ("columns", cols)):
        alternating = sum(1 for n in counts_ if n >= MIN_CROSSINGS) / SAMPLES
        if alternating < MIN_AXIS_FRACTION:
            return False, (
                f"only {alternating:.0%} of {name} alternate between the two "
                "colors: not a checkerboard (stripes or flat halves?)"
            )
        mean = sum(counts_) / SAMPLES
        if mean > MAX_CROSSINGS:
            return False, f"{name} flip colors {mean:.1f}x per line: noise, not cells"
        if mean < MIN_MEAN_CROSSINGS:
            return False, (
                f"{name} flip colors only {mean:.1f}x per line "
                f"(< {MIN_MEAN_CROSSINGS}): too few cells"
            )
    if is_striped(classes):
        return False, "pattern is constant along one direction: stripes, not cells"
    return True, (
        f"checkerboard {tuple(round(v) for v in a)}/{tuple(round(v) for v in b)}, {share[0] / total:.0%}/{share[1] / total:.0%}, "
        f"{sum(rows) / SAMPLES:.1f} row / {sum(cols) / SAMPLES:.1f} column crossings"
    )


def main(argv):
    usage = "usage: assert-checkerboard.py <image.bmp> [--fraction F]"
    fraction = 0.4
    if "--fraction" in argv:
        i = argv.index("--fraction")
        try:
            fraction = float(argv[i + 1])
        except (IndexError, ValueError):
            sys.exit(usage)
        argv = argv[:i] + argv[i + 2 :]
    if len(argv) != 2 or not 0.0 < fraction <= 1.0:
        sys.exit(usage)
    width, height, pixel = load_bmp(argv[1])
    ok, message = analyse(width, height, pixel, fraction)
    if not ok:
        sys.exit(f"{argv[1]}: {message}")
    print(f"{argv[1]}: {message} -- OK")


if __name__ == "__main__":
    main(sys.argv)
