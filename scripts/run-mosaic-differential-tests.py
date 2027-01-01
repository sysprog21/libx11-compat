#!/usr/bin/env python3
import differential
from differential import (
    CAPTURE_FINISH_SH,
    compiler_setup_sh,
    NEED_SH,
    q,
    run_logged_sh,
)


def remote_script(args, remote_repo):
    clean_remote = ""
    if args.clean:
        clean_remote = (
            f"rm -rf {q(remote_repo + '/build/mosaic-system-motif')} "
            f"{q(remote_repo + '/build/mosaic-system-out')} "
            f"{q(remote_repo + '/build/mosaic-system')} "
            f"{q(args.remote_root + '/screens')} "
            f"{q(args.remote_root + '/logs')}\n"
        )

    install_deps = ""
    if args.install_deps:
        install_deps = """
if command -v apt-get >/dev/null 2>&1; then
    export DEBIAN_FRONTEND=noninteractive
    sudo apt-get update || true
    sudo apt-get install -y --no-install-recommends \\
        autoconf automake bison build-essential ca-certificates git \\
        imagemagick libtool make pkg-config python3-pil rsync xauth xvfb \\
        xdotool libice-dev libsm-dev libx11-dev libxext-dev libxmu-dev libxpm-dev \\
        libfontconfig1-dev libxft-dev libxt-dev
fi
"""

    # Offset compat-side Xvfb by 1 so the parallel screenshot block can
    # run system-side and compat-side captures concurrently without lock
    # collisions on the X server socket.
    compat_display_num = int(args.display) + 1

    return f"""
set -eu

{install_deps}

{NEED_SH}

need autoreconf
need "${{DIFF_CC:-gcc}}"
# The system-side Motif build preprocesses with CPP="gcc -E", so gcc is
# required even when DIFF_CC selects another compiler.
need gcc
need git
need import
need make
need pkg-config
need python3
need rsync
need Xvfb
need xdotool
if command -v yacc >/dev/null 2>&1; then
    yacc_bin=yacc
elif command -v bison >/dev/null 2>&1; then
    yacc_bin="bison -y"
else
    echo "missing required command: yacc or bison" >&2
    exit 127
fi

remote_root={q(args.remote_root)}
repo={q(remote_repo)}
system_build="$repo/build/mosaic-system-motif"
system_out="$repo/build/mosaic-system-out"
system_mosaic="$repo/build/mosaic-system"
system_logs="$remote_root/logs/system"
compat_logs="$remote_root/logs/compat"
system_screens="$remote_root/screens/system"
compat_screens="$remote_root/screens/compat"
fixture="$repo/tests/ui/fixtures/mosaic/link-index.html"
display=:{q(args.display)}
compat_display=:{compat_display_num}
replay={q(args.replay)}

{run_logged_sh()}

capture_mosaic() {{
    name=$1
    bin=$2
    workdir=$3
    libpath=$4
    log_dir=$5
    screen_dir=$6
    input_backend=$7
    replay_out="$remote_root/replay-$name"
    rm -rf "$replay_out" "$remote_root/home-$name"
    mkdir -p "$log_dir" "$screen_dir" "$remote_root/home-$name"
    # Read display from the current env so the parallel capture
    # subshells can each target their own Xvfb. Strip the leading
    # colon and any trailing .screen suffix to recover the numeric
    # display index that run-ui-replay's --display flag wants.
    display_num=${{DISPLAY#:}}
    display_num=${{display_num%%.*}}
    python3 "$repo/scripts/run-ui-replay.py" \\
        --name "mosaic-$name-link" \\
        --app "$bin" \\
        --app-arg=-geometry --app-arg=900x720+0+0 \\
        --app-arg "file://localhost$fixture" \\
        --workdir "$workdir" \\
        --replay "$repo/tests/ui/replays/$replay" \\
        --out-root "$replay_out" \\
        --display "$display_num" \\
        --geometry {q(args.geometry)} \\
        --input-backend "$input_backend" \\
        --screenshot-command import \\
        --screenshot-region 0,0,900,720 \\
        --env DISPLAY="$DISPLAY" \\
        --env HOME="$remote_root/home-$name" \\
        --env LD_LIBRARY_PATH="$libpath${{LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}}" \\
        --env XAPPLRESDIR="$workdir" \\
        --env XFILESEARCHPATH="$workdir/%N:$workdir/%N.ad"
    cp "$replay_out"/screens/*.png "$screen_dir"/
    cp "$replay_out"/results.tsv "$log_dir/results.tsv"
    cp "$replay_out"/junit.xml "$log_dir/junit.xml"
    cp "$replay_out"/logs/* "$log_dir"/ 2>/dev/null || true
}}

{clean_remote}
rm -rf "$remote_root/screens" "$remote_root/logs" "$remote_root"/replay-*
mkdir -p "$system_build" "$system_out" "$system_mosaic" "$system_logs" \\
    "$compat_logs" "$system_screens" "$compat_screens" "$remote_root/logs"

# compiler_setup_sh fronts ccache via PATH rather than CC="ccache gcc" so
# recursive Makefiles that pass $(CC) unquoted to a sub-make (Mosaic's
# makefiles/Makefile.linux is one) do not tokenize it into "CC=ccache gcc".
{compiler_setup_sh(legacy=True)}

motif_src="$repo/build/upstream/motif"

# Pre-extract upstream Motif + Mosaic so the parallel compat-side and
# system-side builds below don't race on the source / autoreconf steps.
# Each make is a no-op when the actions/cache step already restored
# the matching cache.
(cd "$repo" && make build/upstream/motif/.autogen-stamp build/upstream/mosaic/.source-stamp)

# Run compat-side and system-side builds concurrently. They write into
# disjoint trees ($repo/build/mosaic vs $system_build / $system_mosaic)
# and share only the read-only upstream sources. ccache is process-safe
# via its own locking.
compat_make_log="$remote_root/logs/compat-make.log"
: >"$compat_make_log"
(
    set -e
    cd "$repo"
    make -j{q(args.jobs)} CC="$cc_wrapped" mosaic
) >"$compat_make_log" 2>&1 &
compat_pid=$!

(
    set -e
    cd "$system_build"
    if [ ! -f .configure-stamp ]; then
        : >"$remote_root/logs/system-motif-configure.log"
        run_logged "$remote_root/logs/system-motif-configure.log" env \\
            CC="$cc_wrapped" \\
            CPP="gcc -E" \\
            CFLAGS="-g -O0 -include stdlib.h" \\
            YACC="$yacc_bin" \\
            "$motif_src/configure" \\
            --prefix="$system_out/motif-install" \\
            --disable-glw \\
            --disable-tests \\
            --with-jpeg=no \\
            --with-png=no \\
            --with-xrandr=no \\
            --with-xcursor=no \\
            --with-xinerama=no
        touch .configure-stamp
    fi
    : >"$remote_root/logs/system-motif-build.log"
    run_logged "$remote_root/logs/system-motif-build.log" make -j{q(args.jobs)} -C config
    run_logged "$remote_root/logs/system-motif-build.log" make -j{q(args.jobs)} -C lib/Xm CC="$cc_wrapped" CFLAGS="-g -O0 -include stdlib.h"
    run_logged "$remote_root/logs/system-motif-build.log" make -j{q(args.jobs)} -C lib/Mrm CC="$cc_wrapped" CFLAGS="-g -O0 -include stdlib.h"

    rm -rf "$system_mosaic/source"
    mkdir -p "$system_mosaic/source"
    tar --exclude .git --exclude '*.o' --exclude '*.a' \\
        --exclude '*.dSYM' --exclude src/Mosaic \\
        -cf - -C "$repo/build/upstream/mosaic" . | tar -xf - -C "$system_mosaic/source"
    for patch_file in "$repo"/compat/mosaic-patches/*.patch; do
        [ -e "$patch_file" ] || continue
        patch -d "$system_mosaic/source" -p1 < "$patch_file"
    done
    touch "$system_mosaic/source/config.h"

    x11_cflags=$(pkg-config --cflags x11 xext xmu xt xpm 2>/dev/null || true)
    x11_libs=$(pkg-config --libs x11 xext xmu xt xpm 2>/dev/null || \\
        printf '%s\\n' "-lXext -lXmu -lXt -lXpm -lX11")
    motif_cflags="-I$motif_src/lib -I$system_build/lib"
    motif_libs="-L$system_build/lib/Xm/.libs -L$system_build/lib/Mrm/.libs"
    : >"$remote_root/logs/system-mosaic-build.log"
    run_logged "$remote_root/logs/system-mosaic-build.log" \\
        make -j{q(args.jobs)} -C "$system_mosaic/source" -f makefiles/Makefile.linux \\
            MAKEFLAGS= MFLAGS= \\
            CC="$cc_wrapped" \\
            RANLIB=ranlib \\
            CFLAGS="-O0 -g -std=gnu89 -fcommon -w -DMOTIF -DMOTIF1_2 -DLINUX -DXMOSAIC -D_GNU_SOURCE -D_DARWIN_C_SOURCE" \\
            sysconfigflags="-DMOTIF -DMOTIF1_2 -DLINUX" \\
            prereleaseflags="" \\
            customflags='-DHOME_PAGE_DEFAULT=\\\\\\"http://info.cern.ch/\\\\\\"' \\
            xinc="$motif_cflags $x11_cflags" \\
            xlibs="-lXm $x11_libs" \\
            ldflags="$motif_libs -Wl,-rpath,$system_build/lib/Xm/.libs -Wl,-rpath,$system_build/lib/Mrm/.libs" \\
            pngflags="" \\
            pnglibs="" \\
            jpegflags="" \\
            jpeglibs="" \\
            krbflags="" \\
            krblibs="" \\
            syslibs="-lm" \\
            default
) &
system_pid=$!

compat_status=0
wait "$compat_pid" || compat_status=$?
system_status=0
wait "$system_pid" || system_status=$?

# Surface diagnostics for any failed side before exiting; show both
# tails when both fail so the first-listed exit code does not mask a
# concurrent failure on the other side.
if [ "$compat_status" -ne 0 ]; then
    echo "compat-side build failed (exit $compat_status); see $compat_make_log" >&2
    tail -60 "$compat_make_log" >&2 || true
fi
if [ "$system_status" -ne 0 ]; then
    echo "system-side build failed (exit $system_status); see system-motif-build.log / system-mosaic-build.log" >&2
    tail -60 "$remote_root/logs/system-motif-build.log" >&2 || true
    tail -60 "$remote_root/logs/system-mosaic-build.log" >&2 || true
fi
[ "$compat_status" -eq 0 ] || exit "$compat_status"
[ "$system_status" -eq 0 ] || exit "$system_status"

rm -f "/tmp/.X{q(args.display)}-lock" "/tmp/.X{compat_display_num}-lock"
Xvfb "$display" -screen 0 {q(args.geometry)} >"$remote_root/xvfb-system.log" 2>&1 &
xvfb_pid=$!
Xvfb "$compat_display" -screen 0 {q(args.geometry)} >"$remote_root/xvfb-compat.log" 2>&1 &
compat_xvfb_pid=$!
trap 'kill "$xvfb_pid" "$compat_xvfb_pid" >/dev/null 2>&1 || true' EXIT
sleep 1

# Mosaic system-side and compat-side captures each run a replay
# scripted against the binary; running them on disjoint X servers in
# parallel cuts the capture phase by roughly half.
system_cap_log="$remote_root/logs/system-capture.log"
compat_cap_log="$remote_root/logs/compat-capture.log"
: >"$system_cap_log"
: >"$compat_cap_log"

(
    set -e
    export DISPLAY="$display"
    capture_mosaic system \\
        "$system_mosaic/source/src/Mosaic" \\
        "$system_mosaic/source" \\
        "$system_build/lib/Xm/.libs:$system_build/lib/Mrm/.libs" \\
        "$system_logs" \\
        "$system_screens" \\
        xdotool
) >"$system_cap_log" 2>&1 &
system_cap_pid=$!

(
    set -e
    export DISPLAY="$compat_display"
    capture_mosaic compat \\
        "$repo/build/mosaic/source/src/Mosaic" \\
        "$repo/build/mosaic/source" \\
        "$repo/build:$repo/build/motif-install/lib" \\
        "$compat_logs" \\
        "$compat_screens" \\
        internal
) >"$compat_cap_log" 2>&1 &
compat_cap_pid=$!

{CAPTURE_FINISH_SH}

"""


def add_arguments(parser):
    differential.add_knob(parser, "--replay", "MOSAIC_DIFF_REPLAY")


def check_arguments(parser, args):
    if not args.replay:
        parser.error("--replay not set: run through make check-differential-mosaic")
    if "/" in args.replay or args.replay.startswith("."):
        parser.error("--replay must name a replay file under tests/ui/replays")


if __name__ == "__main__":
    differential.main(
        "mosaic",
        (
            "Build Mosaic on a Linux SSH host against system libX11 and "
            "libx11-compat, capture screenshots under Xvfb, and compare output."
        ),
        remote_script,
        add_arguments=add_arguments,
        check_arguments=check_arguments,
        region=False,
    )
