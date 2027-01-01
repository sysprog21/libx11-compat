#!/usr/bin/env python3
import differential
from differential import (
    MERGE_REPLAY_RESULTS_PY,
    CAPTURE_FINISH_SH,
    compiler_setup_sh,
    NEED_SH,
    q,
    run_logged_sh,
    WAIT_FOR_DISPLAY_SH,
)


def remote_script(args, remote_repo):
    clean_remote = ""
    if args.clean:
        clean_remote = (
            f"rm -rf {q(args.remote_root + '/system-xephem')} "
            f"{q(args.remote_root + '/screens')} "
            f"{q(args.remote_root + '/logs')}\n"
        )

    install_deps = ""
    if args.install_deps:
        install_deps = """
if command -v apt-get >/dev/null 2>&1; then
    export DEBIAN_FRONTEND=noninteractive
    # Do not let an unrelated third-party repo with a transient GPG or
    # signature error abort the whole differential: the metadata refresh
    # is best-effort, and the install below still fails loudly if a
    # package we actually need cannot be resolved from the cached lists.
    sudo apt-get update || true
    sudo apt-get install -y --no-install-recommends \\
        autoconf automake build-essential ca-certificates git imagemagick \\
        libmotif-dev libssl-dev libx11-dev libxext-dev libxmu-dev libxt-dev \\
        make patch pkg-config python3 python3-pil rsync xauth xvfb xdotool
fi
"""

    # Offset compat-side Xvfb by 1 so the parallel screenshot block
    # below can run system-side and compat-side captures concurrently.
    compat_display_num = int(args.display) + 1

    return f"""
set -eu

{install_deps}

{NEED_SH}

need "${{DIFF_CC:-gcc}}"
need import
need make
need patch
need pkg-config
need python3
need rsync
need Xvfb
need xdotool

remote_root={q(args.remote_root)}
repo={q(remote_repo)}
system_build="$remote_root/system-xephem"
system_logs="$remote_root/logs/system"
compat_logs="$remote_root/logs/compat"
system_screens="$remote_root/screens/system"
compat_screens="$remote_root/screens/compat"
display=:{q(args.display)}
compat_display=:{compat_display_num}

{run_logged_sh()}

capture_xephem() {{
    name=$1
    app=$2
    workdir=$3
    replay=$4
    libpath=$5
    log_dir=$6
    screen_dir=$7
    input_backend=$8
    replay_out="$remote_root/replay-$name"
    rm -rf "$replay_out" "$remote_root/home-$name"
    mkdir -p "$log_dir" "$screen_dir" "$remote_root/home-$name/Library"
    lib_env="$libpath"
    if [ -n "${{LD_LIBRARY_PATH:-}}" ]; then
        if [ -n "$lib_env" ]; then
            lib_env="$lib_env:$LD_LIBRARY_PATH"
        else
            lib_env="$LD_LIBRARY_PATH"
        fi
    fi
    # Read display from the current env so the parallel capture
    # subshells can each target their own Xvfb. Strip the leading
    # colon and any trailing .screen suffix to recover the numeric
    # display index that run-ui-replay's --display flag wants.
    display_num=${{DISPLAY#:}}
    display_num=${{display_num%%.*}}
    python3 "$repo/scripts/run-ui-replay.py" \\
        --name "$replay" \\
        --app "$app" \\
        --workdir "$workdir" \\
        --replay "$repo/tests/ui/replays/$replay.replay" \\
        --out-root "$replay_out" \\
        --display "$display_num" \\
        --geometry {q(args.geometry)} \\
        --input-backend "$input_backend" \\
        --screenshot-command import \\
        --screenshot-region {q(args.screenshot_region)} \\
        --env DISPLAY="$DISPLAY" \\
        --env HOME="$remote_root/home-$name" \\
        --env LD_LIBRARY_PATH="$lib_env"
    python3 - "$replay_out/results.tsv" "$log_dir/results.tsv" "$replay" \\
        "$screen_dir" <<'PY'
{MERGE_REPLAY_RESULTS_PY}
PY
    cp "$replay_out"/junit.xml "$log_dir/junit.xml"
    cp "$replay_out"/logs/* "$log_dir"/ 2>/dev/null || true
}}

{clean_remote}
rm -rf "$remote_root/screens" "$remote_root/logs" "$remote_root"/replay-*
mkdir -p "$system_build/source" "$system_logs" "$compat_logs" \\
    "$system_screens" "$compat_screens" "$remote_root/logs"

{compiler_setup_sh()}

# Fetch upstream XEphem once before the parallel builds. Both the
# compat-side `make xephem` and the system-side tar below read from
# this single read-only checkout. Stage the upstream libX11 headers and
# sources in the same serial step: the in-tree compat objects include
# staged headers like locking.h via -iquote build/upstream/src, but the
# generic $(OUT)/%.o rule has no order-only edge on the staging stamp,
# so a high -j compat build can compile src/display.c before the stage
# completes. Pre-building the stamp here closes that race.
(cd "$repo" && make build/upstream/xephem-src/.source-stamp \
    build/upstream/include/.upstream-stamp)

# Run compat-side and system-side builds concurrently. They write into
# disjoint trees ($repo/build/xephem vs $system_build/source) and share
# only the read-only upstream checkout. ccache is process-safe via its
# own locking.
compat_make_log="$remote_root/logs/compat-make.log"
: >"$compat_make_log"
(
    set -e
    cd "$repo"
    make -j{q(args.jobs)} CC="$cc_wrapped" xephem
) >"$compat_make_log" 2>&1 &
compat_pid=$!

(
    set -e
    rm -rf "$system_build/source"
    mkdir -p "$system_build/source"
    tar --exclude .git --exclude '*.o' --exclude '*.a' --exclude '*.dSYM' \\
        --exclude GUI/xephem/xephem \\
        -cf - -C "$repo/build/upstream/xephem-src" . | \\
        tar -xf - -C "$system_build/source"
    : >"$remote_root/logs/system-build.log"
    # Apply the same source patches the compat build applies (see
    # mk/xephem.mk): the ShareDir default define and the degenerate
    # polyline guard. patch -p1 mirrors the in-tree recipe.
    for p in "$repo"/compat/xephem-patches/*.patch; do
        run_logged "$remote_root/logs/system-build.log" \\
            patch -d "$system_build/source" -p1 -i "$p"
    done
    # Build XEphem's bundled support libraries first; the GUI link line
    # pulls them in via LIBLIB. Built serially to match the in-tree
    # recipe; they are small.
    for d in libastro libip libjpegd liblilxml libpng libz; do
        run_logged "$remote_root/logs/system-build.log" \\
            env -u MAKEFLAGS -u MFLAGS \\
                make -C "$system_build/source/$d" CC="$cc_wrapped"
    done
    # Build the GUI binary against the SYSTEM OpenMotif + system X11.
    # MOTIFI=/usr/include holds Xm/, MOTIFL the x86_64 multiarch lib
    # dir. sharedir_def is assembled with literal backslash-quotes so
    # the GUI Makefile's $(CC) ... $(PLATI) re-expansion hands gcc a
    # C string literal for -DXEPHEM_DEFAULT_SHAREDIR.
    sys_gui="$system_build/source/GUI/xephem"
    sharedir_def='-DXEPHEM_DEFAULT_SHAREDIR=\\"'"$sys_gui"'\\"'
    run_logged "$remote_root/logs/system-build.log" \\
        env -u MAKEFLAGS -u MFLAGS \\
            make -C "$sys_gui" xephem \\
                CC="$cc_wrapped" \\
                MOTIFI=/usr/include \\
                MOTIFL=/usr/lib/x86_64-linux-gnu \\
                PLATI="$sharedir_def" \\
                PLATL="" \\
                XLIBS="-lXm -lXt -lXmu -lXext -lX11" \\
                LIBS='$(XLIBS) $(LIBLIB) -lm -lssl -lcrypto'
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
    echo "system-side build failed (exit $system_status); see system-build.log" >&2
    tail -60 "$remote_root/logs/system-build.log" >&2 || true
fi
[ "$compat_status" -eq 0 ] || exit "$compat_status"
[ "$system_status" -eq 0 ] || exit "$system_status"

test -x "$system_build/source/GUI/xephem/xephem" || {{
    echo "missing system XEphem binary" >&2
    exit 1
}}
test -x "$repo/build/xephem/source/GUI/xephem/xephem" || {{
    echo "missing compat XEphem binary" >&2
    exit 1
}}

rm -f "/tmp/.X{q(args.display)}-lock" "/tmp/.X{compat_display_num}-lock"
Xvfb "$display" -screen 0 {q(args.geometry)} >"$remote_root/xvfb-system.log" 2>&1 &
xvfb_pid=$!
Xvfb "$compat_display" -screen 0 {q(args.geometry)} >"$remote_root/xvfb-compat.log" 2>&1 &
compat_xvfb_pid=$!
trap 'kill "$xvfb_pid" "$compat_xvfb_pid" >/dev/null 2>&1 || true' EXIT

# Wait for each Xvfb to accept connections instead of sleeping a fixed
# second. On a loaded headless runner the server can take longer than a
# second to come up, and a fixed sleep then races the first xephem
# launch and xdotool query against a display that is not listening yet,
# surfacing as a spurious capture timeout. Probe with xdotool (already a
# hard dependency above; xdpyinfo is not in the differential package set)
# and fail fast if an Xvfb died, e.g. on a stale display lock.
{WAIT_FOR_DISPLAY_SH}
wait_for_display "$display" "$xvfb_pid"
wait_for_display "$compat_display" "$compat_xvfb_pid"

# Run the startup replay for both sides concurrently on separate Xvfb
# instances so the capture phase scales with one side rather than both.
system_cap_log="$remote_root/logs/system-capture.log"
compat_cap_log="$remote_root/logs/compat-capture.log"
: >"$system_cap_log"
: >"$compat_cap_log"
echo "xephem differential: diffing startup" >&2

(
    set -e
    export DISPLAY="$display"
    capture_xephem system-startup \\
        "$system_build/source/GUI/xephem/xephem" \\
        "$system_build/source/GUI/xephem" \\
        xephem-startup-differential \\
        "" \\
        "$system_logs" \\
        "$system_screens" \\
        xdotool
) >"$system_cap_log" 2>&1 &
system_cap_pid=$!

(
    set -e
    export DISPLAY="$compat_display"
    capture_xephem compat-startup \\
        "$repo/build/xephem/source/GUI/xephem/xephem" \\
        "$repo/build/xephem/source/GUI/xephem" \\
        xephem-startup-differential \\
        "$repo/build" \\
        "$compat_logs" \\
        "$compat_screens" \\
        internal
) >"$compat_cap_log" 2>&1 &
compat_cap_pid=$!

{CAPTURE_FINISH_SH}"""


if __name__ == "__main__":
    differential.main(
        "xephem",
        (
            "Build XEphem on a Linux SSH host against system OpenMotif and "
            "libx11-compat, capture the startup screenshot, and compare output."
        ),
        remote_script,
        sync_excludes=["/.git/", "/externals/"],
    )
