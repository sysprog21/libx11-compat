#!/bin/sh
# Fetch the pinned Mesa GLU source tree with plain git.
#
# Magic's OpenGL display driver (grtogl) calls gluTess* for polygon rendering,
# so build-ogl-userlibs.sh compiles the GLU tessellator from
# third_party/glu/src/libtess into build/libGLU.1.dylib. The tree is fetched on
# demand rather than vendored, and make clean does not remove it, so an existing
# checkout at the pin is reused (and reset to the pin below so a stray edit
# cannot leak into the build).
#
# The pin lives in scripts/glu-pin.txt as the single source of truth. A shallow
# single-commit fetch keeps the download small.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
DEST="$ROOT/third_party/glu"

# Read the pin defensively: a missing file must reach the explicit error below
# rather than abort the script on the input redirection under set -e.
PIN=""
if [ -f "$ROOT/scripts/glu-pin.txt" ]; then
    PIN="$(tr -d '\r\n' <"$ROOT/scripts/glu-pin.txt")"
fi
[ -n "$PIN" ] || {
    echo "fetch-glu.sh: scripts/glu-pin.txt missing or empty" >&2
    exit 1
}

"$ROOT/scripts/fetch-git-pin.sh" "$DEST" "$PIN" \
    https://gitlab.freedesktop.org/mesa/glu.git \
    https://github.com/gaming-vault/mesa-glu \
    https://github.com/sgothel/glutess2
echo "glu at $PIN"
