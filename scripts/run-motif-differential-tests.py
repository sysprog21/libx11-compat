#!/usr/bin/env python3
import os
import sys
import differential
from differential import (
    CAPTURE_FINISH_SH,
    compiler_setup_sh,
    NEED_SH,
    q,
    run_logged_sh,
)

REPRESENTATIVE_FILTER = (
    r"programs/(ColorSel/colordemo|Ext18List/ext18list|TabStack/tabstack|"
    r"draw/draw|fileview/fileview|i18ninput/i18ninput|workspace/wsm)"
)


def effective_filter(args):
    if args.filter:
        return args.filter
    if args.mode == "representative":
        return args.representative_filter
    return None


def remote_script(args, remote_repo):
    filter_export = ""
    if effective_filter(args):
        filter_export = (
            "export MOTIF_DEMO_SCREENSHOT_FILTER=" f"{q(effective_filter(args))}\n"
        )

    clean_remote = ""
    if args.clean:
        clean_remote = (
            f"rm -rf {q(args.remote_root + '/system-build')} "
            f"{q(args.remote_root + '/system-out')} "
            f"{q(args.remote_root + '/screens')}\n"
        )

    install_deps = ""
    if args.install_deps:
        install_deps = """
if command -v apt-get >/dev/null 2>&1; then
    export DEBIAN_FRONTEND=noninteractive
    sudo apt-get update || true
    sudo apt-get install -y --no-install-recommends \\
        autoconf automake bison build-essential ca-certificates git \\
        imagemagick libtool make pkg-config rsync xauth xvfb \\
        xdotool libfontconfig1-dev libice-dev libsm-dev libx11-dev libxext-dev \\
        libxft-dev libxmu-dev libxt-dev
fi
"""

    replay_deps = "need xdotool\n" if args.replay_smoke else ""

    # The parallel screenshot capture runs system-side and compat-side
    # demos concurrently on separate Xvfb instances. Pick a numeric
    # display offset by one so the two X servers do not collide on lock
    # files or socket paths.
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
{replay_deps}if command -v yacc >/dev/null 2>&1; then
    yacc_bin=yacc
elif command -v bison >/dev/null 2>&1; then
    yacc_bin="bison -y"
else
    echo "missing required command: yacc or bison" >&2
    exit 127
fi

remote_root={q(args.remote_root)}
repo={q(remote_repo)}
system_build="$remote_root/system-build"
system_out="$remote_root/system-out"
system_screens="$remote_root/screens/system"
compat_screens="$remote_root/screens/compat"
system_logs="$remote_root/logs/system"
compat_logs="$remote_root/logs/compat"
system_build_log="$remote_root/logs/system-build.log"
system_config_log="$remote_root/logs/system-configure.log"
display=:{q(args.display)}
compat_display=:{compat_display_num}

{run_logged_sh()}

write_wsm_home() {{
    home_dir=$1
    mkdir -p "$home_dir"
    cat >"$home_dir/.wsmdb" <<'WSMEOF'
wsm_WSM.WSM.0.linked:True
wsm_WSM.WSM.0.allWorkspaces:True
wsm_WSM.WSM.0.linkedRoom.hidden:0
saveAsShell_WSM*allWorkspaces:True
configureShell_WSM*allWorkspaces:True
nameShell_WSM*allWorkspaces: True
backgroundShell_WSM*allWorkspaces:True
deleteShell_WSM*allWorkspaces:True
occupyShell_WSM*allWorkspaces:True
WSMEOF
}}

run_motif_replay() {{
    name=$1
    replay=$2
    app=$3
    workdir=$4
    libpath=$5
    log_dir=$6
    screen_dir=$7
    home_dir=$8
    input_backend=$9
    replay_out="$remote_root/replay-$name"
    rm -rf "$replay_out"
    mkdir -p "$log_dir" "$screen_dir"
    python3 "$repo/scripts/run-ui-replay.py" \\
        --name "$name" \\
        --app "$app" \\
        --workdir "$workdir" \\
        --replay "$repo/tests/ui/replays/$replay" \\
        --out-root "$replay_out" \\
        --display {q(args.display)} \\
        --geometry {q(args.geometry)} \\
        --input-backend "$input_backend" \\
        --screenshot-command import \\
        --env DISPLAY="$display" \\
        --env HOME="$home_dir" \\
        --env LD_LIBRARY_PATH="$libpath${{LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}}" \\
        --env XAPPLRESDIR="$(dirname "$app")" \\
        --env XFILESEARCHPATH="$(dirname "$app")/%N.ad:$(dirname "$app")/%N:$motif_src/demos/$(basename "$(dirname "$app")")/%N.ad:$motif_src/demos/$(basename "$(dirname "$app")")/%N"
    # Replay assertions are enforced by run-ui-replay itself. Keep their
    # screenshots out of the differential screenshot directories so these
    # smoke interactions do not require symmetric reference/local frames.
    cp "$replay_out"/junit.xml "$log_dir/$name-junit.xml"
    if [ -f "$log_dir/results.tsv" ]; then
        tail -n +2 "$replay_out/results.tsv" >>"$log_dir/results.tsv"
    else
        cp "$replay_out/results.tsv" "$log_dir/results.tsv"
    fi
    cp "$replay_out"/logs/* "$log_dir"/ 2>/dev/null || true
}}

{clean_remote}
rm -rf "$remote_root/screens" "$remote_root/logs" "$remote_root"/replay-*
mkdir -p "$system_build" "$system_out" "$system_screens" "$compat_screens" \\
    "$system_logs" "$compat_logs"
: >"$system_build_log"

{compiler_setup_sh()}

motif_src="$repo/build/upstream/motif"

# Pre-extract upstream Motif so the parallel compat-side and system-side
# builds below don't race on the source / autoreconf step. The make
# rule is a no-op when the actions/cache step already restored the
# motif-src cache; on a cache miss it clones + autoreconfs once.
(cd "$repo" && make build/upstream/motif/.autogen-stamp)

# Run compat-side and system-side builds concurrently. They write into
# disjoint trees ($repo/build/motif-demos vs $system_build) and share
# only the read-only upstream source. ccache is process-safe via its
# own locking. Per-side stdout/stderr is captured to a dedicated log so
# failure triage stays unambiguous.
compat_make_log="$remote_root/logs/compat-make.log"
: >"$compat_make_log"
(
    set -e
    cd "$repo"
    make -j{q(args.jobs)} CC="$cc_wrapped" motif-demos
) >"$compat_make_log" 2>&1 &
compat_pid=$!

(
    set -e
    cd "$system_build"
    if [ ! -f .configure-stamp ]; then
        : >"$system_config_log"
        run_logged "$system_config_log" env \\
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
            --with-xinerama=no \\
            --enable-demos
        touch .configure-stamp
    fi
    run_logged "$system_build_log" make -j{q(args.jobs)} -C config
    run_logged "$system_build_log" make -j{q(args.jobs)} -C lib/Xm CC="$cc_wrapped" CFLAGS="-g -O0 -include stdlib.h"
    run_logged "$system_build_log" make -j{q(args.jobs)} -C lib/Mrm CC="$cc_wrapped" CFLAGS="-g -O0 -include stdlib.h"
    run_logged "$system_build_log" make -j{q(args.jobs)} -C tools/wml CC="$cc_wrapped" CPP="gcc -E" CFLAGS="-g -O0 -include stdlib.h"
    run_logged "$system_build_log" make -j{q(args.jobs)} -C clients/uil CC="$cc_wrapped" CPP="gcc -E" CFLAGS="-g -O0 -include stdlib.h"
    run_logged "$system_build_log" make -j{q(args.jobs)} -C demos CC="$cc_wrapped" CPP="gcc -E" CFLAGS="-g -O0 -include stdlib.h"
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
    echo "system-side build failed (exit $system_status); see $system_build_log" >&2
    tail -60 "$system_build_log" >&2 || true
fi
[ "$compat_status" -eq 0 ] || exit "$compat_status"
[ "$system_status" -eq 0 ] || exit "$system_status"

rm -f "/tmp/.X{q(args.display)}-lock" "/tmp/.X{compat_display_num}-lock"
Xvfb "$display" -screen 0 {q(args.geometry)} \\
    >"$remote_root/xvfb-system.log" 2>&1 &
xvfb_pid=$!
Xvfb "$compat_display" -screen 0 {q(args.geometry)} \\
    >"$remote_root/xvfb-compat.log" 2>&1 &
compat_xvfb_pid=$!
trap 'kill "$xvfb_pid" "$compat_xvfb_pid" >/dev/null 2>&1 || true' EXIT
sleep 1

export MOTIF_SCREENSHOT_COMMAND=import
export MOTIF_DEMO_SCREENSHOT_SECONDS={q(args.seconds)}
export MOTIF_DEMO_SOURCE_DIR="$motif_src"
{filter_export}

# Capture system-side and compat-side screenshots on separate Xvfb
# instances in parallel. capture-motif-demo-screenshots.sh runs each
# demo serially and waits MOTIF_DEMO_SCREENSHOT_SECONDS per shot, so
# halving its serial run via two Xvfb is the only way to cut its
# wallclock contribution without dropping demos.
system_cap_log="$remote_root/logs/system-capture.log"
compat_cap_log="$remote_root/logs/compat-capture.log"
: >"$system_cap_log"
: >"$compat_cap_log"

(
    set -e
    export DISPLAY="$display"
    export MOTIF_DEMO_SCREENSHOT_DIR="$system_screens"
    export MOTIF_DEMO_SCREENSHOT_LOG_DIR="$system_logs"
    sh "$repo/scripts/capture-motif-demo-screenshots.sh" "$system_build" "$system_out"
) >"$system_cap_log" 2>&1 &
system_cap_pid=$!

(
    set -e
    export DISPLAY="$compat_display"
    export MOTIF_DEMO_SCREENSHOT_DIR="$compat_screens"
    export MOTIF_DEMO_SCREENSHOT_LOG_DIR="$compat_logs"
    sh "$repo/scripts/capture-motif-demo-screenshots.sh" \\
        "$repo/build/motif-demos" "$repo/build"
) >"$compat_cap_log" 2>&1 &
compat_cap_pid=$!

{CAPTURE_FINISH_SH}
if [ {q("1" if args.replay_smoke else "0")} = 1 ]; then
    export DISPLAY="$display"
    mkdir -p "$remote_root/home-system" "$remote_root/home-compat" \\
        "$remote_root/home-system-wsm" "$remote_root/home-compat-wsm"
    write_wsm_home "$remote_root/home-system-wsm"
    write_wsm_home "$remote_root/home-compat-wsm"
    run_motif_replay \\
        motif-fileview-done \\
        motif-fileview-done.replay \\
        "$system_build/demos/programs/fileview/fileview" \\
        "$system_build/demos/programs/fileview" \\
        "$system_build/lib/Xm/.libs:$system_build/lib/Mrm/.libs:$system_build/clients/uil/.libs" \\
        "$system_logs" \\
        "$system_screens" \\
        "$remote_root/home-system" \\
        xdotool
    run_motif_replay \\
        motif-fileview-done \\
        motif-fileview-done.replay \\
        "$repo/build/motif-demos/demos/programs/fileview/fileview" \\
        "$repo/build/motif-demos/demos/programs/fileview" \\
        "$repo/build/motif-demos/lib/Xm/.libs:$repo/build/motif-demos/lib/Mrm/.libs:$repo/build/motif-demos/clients/uil/.libs:$repo/build" \\
        "$compat_logs" \\
        "$compat_screens" \\
        "$remote_root/home-compat" \\
        internal
    run_motif_replay \\
        motif-wsm-labels \\
        motif-wsm-labels.replay \\
        "$system_build/demos/programs/workspace/wsm" \\
        "$system_build/demos/programs/workspace" \\
        "$system_build/lib/Xm/.libs:$system_build/lib/Mrm/.libs:$system_build/clients/uil/.libs" \\
        "$system_logs" \\
        "$system_screens" \\
        "$remote_root/home-system-wsm" \\
        xdotool
    run_motif_replay \\
        motif-wsm-labels \\
        motif-wsm-labels.replay \\
        "$repo/build/motif-demos/demos/programs/workspace/wsm" \\
        "$repo/build/motif-demos/demos/programs/workspace" \\
        "$repo/build/motif-demos/lib/Xm/.libs:$repo/build/motif-demos/lib/Mrm/.libs:$repo/build/motif-demos/clients/uil/.libs:$repo/build" \\
        "$compat_logs" \\
        "$compat_screens" \\
        "$remote_root/home-compat-wsm" \\
        internal
fi
"""


def compare_args(args):
    return [
        "--allow-diff",
        args.allow_diff,
        "--allow-diff-mae-ceiling",
        str(args.allow_diff_mae_ceiling),
        "--allow-diff-changed-ceiling",
        str(args.allow_diff_changed_ceiling),
    ]


def add_arguments(parser):
    differential.add_knob(parser, "--seconds", "MOTIF_DIFF_SECONDS")
    parser.add_argument(
        "--mode",
        choices=("representative", "full"),
        default="representative",
        help="representative checks selected high-signal demos; full compares all",
    )
    parser.add_argument(
        "--filter",
        default=differential.parse_env_default("MOTIF_DIFF_FILTER", None),
        help="regex passed to screenshot capture",
    )
    parser.add_argument(
        "--representative-filter",
        default=differential.parse_env_default(
            "MOTIF_DIFF_REPRESENTATIVE_FILTER", REPRESENTATIVE_FILTER
        ),
        help="regex used by --mode representative when --filter is not set",
    )
    # Not add_knob: an empty MOTIF_DIFF_ALLOW_DIFF means no exemptions, so only
    # an unset variable counts as missing.
    parser.add_argument(
        "--allow-diff",
        default=os.environ.get("MOTIF_DIFF_ALLOW_DIFF"),
        help="capture-name substrings reported as expected-diff (known bitmap"
        " font parity gaps) that do not fail the suite",
    )
    differential.add_knob(
        parser, "--allow-diff-mae-ceiling", "MOTIF_DIFF_ALLOW_MAE_CEILING", type=float
    )
    differential.add_knob(
        parser,
        "--allow-diff-changed-ceiling",
        "MOTIF_DIFF_ALLOW_CHANGED_CEILING",
        type=float,
    )
    parser.add_argument(
        "--replay-smoke",
        action="store_true",
        default=differential.parse_env_bool("MOTIF_DIFF_REPLAY"),
        help="also run the replay-based fileview Done-button interaction",
    )


def check_arguments(parser, args):
    knobs = (
        "seconds",
        "allow_diff",
        "allow_diff_mae_ceiling",
        "allow_diff_changed_ceiling",
    )
    missing = [k for k in knobs if getattr(args, k) is None]
    if missing:
        parser.error(
            ", ".join("--" + k.replace("_", "-") for k in missing)
            + " not set: run through make check-differential-motif"
        )
    if args.filter and args.mode == "representative":
        print(
            "--filter overrides --mode representative's default filter",
            file=sys.stderr,
        )


if __name__ == "__main__":
    differential.main(
        "motif",
        (
            "Build thentenaar/motif on a Linux SSH host against system libX11 "
            "and libx11-compat, capture demo screenshots under Xvfb, and "
            "compare the rendered output."
        ),
        remote_script,
        add_arguments=add_arguments,
        check_arguments=check_arguments,
        compare_args=compare_args,
        region=False,
    )
