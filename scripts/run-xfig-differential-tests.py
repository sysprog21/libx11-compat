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
            f"rm -rf {q(args.remote_root + '/system-xfig')} "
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
        libfontconfig1-dev libice-dev libsm-dev libx11-dev libxaw7-dev \\
        libxext-dev libxft-dev libxmu-dev libxpm-dev libxt-dev make patch \\
        pkg-config python3 python3-pil rsync xauth xvfb xdotool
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
system_build="$remote_root/system-xfig"
system_logs="$remote_root/logs/system"
compat_logs="$remote_root/logs/compat"
system_screens="$remote_root/screens/system"
compat_screens="$remote_root/screens/compat"
display=:{q(args.display)}
compat_display=:{compat_display_num}

{run_logged_sh()}

capture_xfig() {{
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
    mkdir -p "$log_dir" "$screen_dir" "$remote_root/home-$name"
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
        --app-arg=-geometry --app-arg=1024x768+0+0 \\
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

{compiler_setup_sh(legacy=True)}

# Pre-extract upstream Xfig so the parallel compat-side and
# system-side builds below don't race on the source-stamp step. The
# make rule is a no-op when the actions/cache step already restored
# the xfig-src cache.
(cd "$repo" && make build/upstream/xfig-3.2.9a/.source-stamp)

# Run compat-side and system-side builds concurrently. They write into
# disjoint trees ($repo/build/xfig vs $system_build/source) and share
# only the read-only upstream tarball extraction. ccache is
# process-safe via its own locking.
compat_make_log="$remote_root/logs/compat-make.log"
: >"$compat_make_log"
(
    set -e
    cd "$repo"
    make -j{q(args.jobs)} CC="$cc_wrapped" xfig
) >"$compat_make_log" 2>&1 &
compat_pid=$!

(
    set -e
    rm -rf "$system_build/source"
    mkdir -p "$system_build/source"
    tar --exclude .git --exclude '*.o' --exclude '*.a' --exclude '*.dSYM' \\
        -cf - -C "$repo/build/upstream/xfig-3.2.9a" . | \\
        tar -xf - -C "$system_build/source"
    for patch_file in "$repo"/compat/xfig-patches/*.patch; do
        [ -e "$patch_file" ] || continue
        patch -d "$system_build/source" -p1 < "$patch_file"
    done

    # Configure generates Makefile in the current working directory,
    # not at the configure script's location. cd into the source tree
    # before invoking it so the Makefiles land where the subsequent
    # make -C expects them.
    cd "$system_build/source"

    xfig_flags="--without-xaw3d --without-xi --without-xfig-libraries --disable-tablet"
    : >"$remote_root/logs/system-configure.log"
    run_logged "$remote_root/logs/system-configure.log" \\
        env CC="$cc_wrapped" \\
            CPPFLAGS="$(pkg-config --cflags x11 xext xft xmu xpm xt 2>/dev/null || true)" \\
            LDFLAGS="$(pkg-config --libs-only-L x11 xext xft xmu xpm xt 2>/dev/null || true)" \\
            ./configure \\
                --prefix="$system_build/install" \\
                $xfig_flags
    : >"$remote_root/logs/system-build.log"
    run_logged "$remote_root/logs/system-build.log" make -j{q(args.jobs)}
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
    echo "system-side build failed (exit $system_status); see system-configure.log / system-build.log" >&2
    tail -60 "$remote_root/logs/system-configure.log" >&2 || true
    tail -60 "$remote_root/logs/system-build.log" >&2 || true
fi
[ "$compat_status" -eq 0 ] || exit "$compat_status"
[ "$system_status" -eq 0 ] || exit "$system_status"

test -x "$system_build/source/src/xfig" || {{
    echo "missing system Xfig binary" >&2
    exit 1
}}
test -x "$repo/build/xfig/source/src/xfig" || {{
    echo "missing compat Xfig binary" >&2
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
# second to come up, and the old `sleep 1` then raced the first xfig
# launch and xdotool query against a display that was not listening yet,
# surfacing as a spurious capture timeout. Probe with xdotool (already a
# hard dependency above; xdpyinfo is not in the differential package set)
# and fail fast if an Xvfb died, e.g. on a stale display lock.
{WAIT_FOR_DISPLAY_SH}
wait_for_display "$display" "$xvfb_pid"
wait_for_display "$compat_display" "$compat_xvfb_pid"

# Run the startup replay for both sides concurrently on separate Xvfb
# instances so the capture phase scales with one side rather than both.
# Only startup is diffed; draw-line is intentionally excluded here (see
# the note on the system capture below) and stays covered compat-side by
# check-smoke-xfig.
system_cap_log="$remote_root/logs/system-capture.log"
compat_cap_log="$remote_root/logs/compat-capture.log"
: >"$system_cap_log"
: >"$compat_cap_log"
echo "xfig differential: diffing startup + draw-line" >&2

# Each side runs the startup replay then the draw-line replay in sequence
# on its own Xvfb; the two sides run concurrently. The draw-line replay
# selects the polyline tool at the 3.2.9a grid position and commits a
# segment, so xdotool (system) and the internal backend (compat) both
# render the same canvas. The legacy (32, 96) tool coordinate that the
# smoke replay still uses landed in the inert "Drawing" label band on
# system X11 and selected no tool, which is why the differential could
# not run draw-line until xfig-draw-line-differential re-pointed it.
(
    set -e
    export DISPLAY="$display"
    capture_xfig system-startup \\
        "$system_build/source/src/xfig" \\
        "$system_build/source" \\
        xfig-startup-differential \\
        "" \\
        "$system_logs" \\
        "$system_screens" \\
        xdotool
    capture_xfig system-drawline \\
        "$system_build/source/src/xfig" \\
        "$system_build/source" \\
        xfig-draw-line-differential \\
        "" \\
        "$system_logs" \\
        "$system_screens" \\
        xdotool
) >"$system_cap_log" 2>&1 &
system_cap_pid=$!

(
    set -e
    export DISPLAY="$compat_display"
    capture_xfig compat-startup \\
        "$repo/build/xfig/source/src/xfig" \\
        "$repo/build/xfig/source" \\
        xfig-startup-differential \\
        "$repo/build" \\
        "$compat_logs" \\
        "$compat_screens" \\
        internal
    capture_xfig compat-drawline \\
        "$repo/build/xfig/source/src/xfig" \\
        "$repo/build/xfig/source" \\
        xfig-draw-line-differential \\
        "$repo/build" \\
        "$compat_logs" \\
        "$compat_screens" \\
        internal
) >"$compat_cap_log" 2>&1 &
compat_cap_pid=$!

{CAPTURE_FINISH_SH}"""


if __name__ == "__main__":
    differential.main(
        "xfig",
        (
            "Build Xfig on a Linux SSH host against system libX11 and "
            "libx11-compat, capture representative screenshots, and compare output."
        ),
        remote_script,
    )
