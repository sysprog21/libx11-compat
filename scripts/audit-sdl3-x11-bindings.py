#!/usr/bin/env python3
"""Classify host-to-shim relocations in a glibc LD_DEBUG=bindings trace."""

import argparse
from collections import Counter
import os
from pathlib import Path
import re
import subprocess
import sys

BINDING = re.compile(r"binding file (.+?) \[\d+\] to (.+?) \[\d+\]:.*symbol `([^']+)'")
SHARED_LIBRARY = re.compile(r".+\.so(?:\..*)?")
COMPAT_LIBRARY = re.compile(r"libX[\w-]*-compat\.so(?:\..*)?")
SDL3_LIBRARY = re.compile(r"libSDL3\.so(?:\..*)?")
REQUIRED_EXTENSIONS = {"libXext.so", "libXi.so"}

# Explicitly classify the observed exports. Unknown symbols need review.
DISPLAY_SYMBOLS = frozenset("""
    XAddExtension XChangeProperty XCreateGC XCreateImage XCreatePixmap
    XCreatePixmapCursor XDeleteProperty XESetCloseDisplay XESetCopyEventCookie
    XESetCopyGC XESetCreateFont XESetCreateGC XESetError XESetErrorString
    XESetEventToWire XESetFlushGC XESetFreeFont XESetFreeGC XESetWireToEvent
    XESetWireToEventCookie XFlush XFreeCursor XFreeGC XFreePixmap XGetDefault
    XGetErrorDatabaseText XGetVisualInfo XGetWindowProperty XIfEvent XInitExtension
    XInternAtom XLoadFont XNextRequest XParseColor XPutImage XQueryExtension
    XQueryFont XRenderCreatePicture XRenderFindStandardFormat XRenderFreePicture
    XRenderQueryExtension XRenderQueryVersion XSync
    """.split())
OTHER_SYMBOLS = {
    "XFree": "allocation",
    "XFreeFontInfo": "font-info",
    "XInitImage": "image",
    "_XInitImageFuncPtrs": "image",
    "XSetErrorHandler": "process-wide",
    "XcmsCIELabColorSpace": "process-wide-data",
    "XcmsCIEXYZColorSpace": "process-wide-data",
    "_Xdebug": "process-wide-data",
}


def classify(trace, require_isolated):
    objects = set()
    clashes = set()
    for line in trace:
        match = BINDING.search(line)
        if not match:
            continue
        caller, target = (Path(path).name for path in match.groups()[:2])
        objects.update((caller, target))
        if (
            target == "libX11-compat.so"
            and SHARED_LIBRARY.fullmatch(caller)
            and not COMPAT_LIBRARY.fullmatch(caller)
        ):
            clashes.add((caller, match[3]))

    library_names = {name.partition(".so")[0] + ".so" for name in objects}
    if (
        not {"libX11.so.6", "libX11-compat.so"} <= objects
        or not REQUIRED_EXTENSIONS <= library_names
        or not any(SDL3_LIBRARY.fullmatch(name) for name in objects)
    ):
        print(
            "Incomplete trace: need SDL3, host X11, libXext, libXi and the shim",
            file=sys.stderr,
        )
        return 1

    counts = Counter()
    print("caller\tsymbol\townership")
    for caller, symbol in sorted(clashes):
        owner = (
            "display"
            if symbol in DISPLAY_SYMBOLS
            else OTHER_SYMBOLS.get(symbol, "unknown")
        )
        counts[owner] += 1
        print(f"{caller}\t{symbol}\t{owner}")

    summary = ", ".join(f"{key}={counts[key]}" for key in sorted(counts))
    print(
        f"{len(clashes)} host-to-shim bindings" + (f" ({summary})" if summary else ""),
        file=sys.stderr,
    )
    return int(bool(counts["unknown"] or (require_isolated and clashes)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--trace", type=Path, help="inspect one saved LD_DEBUG trace")
    source.add_argument(
        "--run",
        nargs=argparse.REMAINDER,
        metavar="COMMAND",
        help="run a minimal SDL3 client with eager binding",
    )
    parser.add_argument(
        "--require-isolated",
        action="store_true",
        help="fail on any host-to-shim relocation (requires --run)",
    )
    args = parser.parse_args()
    if args.require_isolated and not args.run:
        parser.error("--require-isolated needs --run to enforce eager binding")

    try:
        if args.trace:
            with args.trace.open(encoding="utf-8", errors="replace") as trace:
                return classify(trace, False)
        if not args.run:
            parser.error("--run needs a command")
        env = dict(os.environ, LD_BIND_NOW="1", LD_DEBUG="bindings", LC_ALL="C")
        env.pop("LD_DEBUG_OUTPUT", None)
        result = subprocess.run(
            args.run,
            env=env,
            stderr=subprocess.PIPE,
            text=True,
            errors="replace",
            check=False,
        )
        if result.returncode:
            print(result.stderr, end="", file=sys.stderr)
            parser.exit(1, f"Probe failed (status {result.returncode})\n")
        return classify(result.stderr.splitlines(), args.require_isolated)
    except OSError as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    sys.exit(main())
