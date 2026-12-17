# XCB Compatibility Coverage

## Building

The layer is opt-in. `XCB=1` builds `libxcb-compat.so`, the
`libX11-xcb-compat.so` bridge and their tests; a default build has none of them.

```sh
make XCB=1
make XCB=1 check-unit
```

## Header staging

The public `xcb/` headers are not tracked and are not copied from a
distribution package. `scripts/sync-upstream-headers.py` builds them into
`build/upstream/include/xcb/` alongside the Xorg headers, from two pinned
release tarballs:

- `libxcb-1.15` ships `xcb.h` and `xcbext.h` in its `src/`.
- `xproto.h` does not exist in any release. libxcb generates it from
  xcb-proto's XML with `src/c_client.py`, so the sync script runs that same
  generator against pinned `xcb-proto-1.15.2` with the arguments libxcb's own
  `src/Makefile.am` passes.

Both tarball digests are verified before use, and the generator inputs are part
of the staging stamp, so a change to either release or to the invocation
restages. `make install` ships the built copies.

## Implemented surface

Requests 1-4, 7-8, 10, 12, 14-24, 53-57, 60-68, 72-73, and 76-77: window
lifecycle and configuration, geometry and tree queries, properties, selections,
pixmaps, graphics contexts, drawing primitives, text and image transfer. The
exact callable ABI is `tests/xcb-symbols.txt`, enforced against the built
library by `scripts/check-xcb-symbols.py` on every `make XCB=1 check-unit`.

Every other core opcode is deferred and deliberately absent from the
export manifest, so a client fails at link time instead of receiving a cookie
that silently never completes.

The staged headers are upstream's own and so declare the whole core protocol:
645 entry points against the 143 this layer exports. That gap is the deferral
made visible. A client that calls a deferred request fails to link, which is the
intended outcome.

## Deliberate limits

`xcb_get_file_descriptor()` returns -1: this backend has no transport socket, so
callers must use the wait and poll entry points rather than integrating a
connection FD into an external `poll(2)` set.

PutImage and GetImage accept `ZPixmap` only. XYBitmap and XYPixmap have a
different payload geometry and left-pad meaning, and the backing store keeps
pixels in Z order, so the other two formats answer `BadValue` rather than
guessing at a conversion.

RENDER, SHM, SHAPE, XFIXES and RANDR are separate extension libraries and are
not part of this layer. DRI, Present, FD passing and authorization transport
have no in-process equivalent at all.

## Differential oracle

`tests/probe-system-xcb.c` exercises the core surface and prints a
screen-independent digest of what it observed. `make check-xcb-reference` runs
it under an isolated Xvfb and compares against `tests/data/xcb-reference.txt`.

The probe currently links system XCB on both sides, so it pins the oracle rather
than this layer. Pointing one of the two runs at `build/pkgconfig/xcb.pc` is
what would turn it into a real differential.
