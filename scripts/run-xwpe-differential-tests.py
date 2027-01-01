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
            f"rm -rf {q(args.remote_root + '/system-xwpe')} "
            f"{q(args.remote_root + '/screens')} "
            f"{q(args.remote_root + '/logs')}\n"
        )

    install_deps = ""
    if args.install_deps:
        install_deps = """
if command -v apt-get >/dev/null 2>&1; then
    export DEBIAN_FRONTEND=noninteractive
    # A transient failure on an unrelated third-party repo must not abort
    # the differential: the metadata refresh is best-effort, and the
    # install below still fails loudly if a package we need is missing.
    sudo apt-get update || true
    sudo apt-get install -y --no-install-recommends \\
        autoconf automake build-essential ca-certificates git imagemagick \\
        libfontconfig1-dev libice-dev libjson-c-dev libncurses-dev libsm-dev \\
        libx11-dev libxext-dev libxft-dev make patch pkg-config python3 \\
        python3-pil rsync xauth xvfb xdotool
fi
"""

    # Offset the compat-side Xvfb by 1 so the two capture subshells below
    # can run system-side and compat-side captures concurrently.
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
system_build="$remote_root/system-xwpe"
system_logs="$remote_root/logs/system"
compat_logs="$remote_root/logs/compat"
system_screens="$remote_root/screens/system"
compat_screens="$remote_root/screens/compat"
display=:{q(args.display)}
compat_display=:{compat_display_num}

{run_logged_sh()}

capture_xwpe() {{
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
    # Recover the numeric display index the parallel capture subshells set
    # in their own env (strip the leading colon and any .screen suffix).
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
        --env XWPE_LIB="$(dirname "$app")" \\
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

# xwpe's File-Manager lists the working directory, so its dialog height and
# vertical centering depend on that directory's contents. Point both sides
# at one fixture directory with identical contents (and an identical
# absolute path, since the tree pane shows it) so the two captures line up
# and the diff reflects rendering, not a different file listing.
fm_fixture="$remote_root/fm-fixture"
rm -rf "$fm_fixture"
mkdir -p "$fm_fixture/subdir"
printf 'alpha\\n' > "$fm_fixture/alpha.txt"
printf 'bravo bravo\\n' > "$fm_fixture/bravo.c"
printf 'charlie\\n' > "$fm_fixture/charlie.h"
printf 'delta delta delta\\n' > "$fm_fixture/delta.md"
printf 'echo\\n' > "$fm_fixture/echo.sh"

{compiler_setup_sh(legacy=True, source_date_epoch=True)}

# Clone upstream xwpe once so the parallel builds below do not race on the
# git checkout. A no-op when the source-stamp is already present.
(cd "$repo" && make build/upstream/xwpe/.source-stamp)

# Build the compat side and the system side concurrently. They write into
# disjoint trees ($repo/build/xwpe vs $system_build/source) and share only
# the read-only upstream clone.
compat_make_log="$remote_root/logs/compat-make.log"
: >"$compat_make_log"
(
    set -e
    cd "$repo"
    make -j{q(args.jobs)} CC="$cc_wrapped" xwpe
) >"$compat_make_log" 2>&1 &
compat_pid=$!

(
    set -e
    rm -rf "$system_build/source"
    mkdir -p "$system_build/source"
    tar --exclude .git --exclude '*.o' --exclude '*.a' \\
        -cf - -C "$repo/build/upstream/xwpe" . | \\
        tar -xf - -C "$system_build/source"
    for patch_file in "$repo"/compat/xwpe-patches/*.patch; do
        [ -e "$patch_file" ] || continue
        patch -d "$system_build/source" -p1 < "$patch_file"
    done

    cd "$system_build/source"

    # Hide cairo / vterm from pkg-config so the system build takes the same
    # Xlib chrome render path the compat build uses, rather than xwpe's
    # cairo frontend. Without this the two sides render through unrelated
    # stacks and the pixel diff is meaningless.
    pc_wrap="$system_build/source/pc-wrap.sh"
    cat > "$pc_wrap" <<'PCW'
#!/bin/sh
for arg do
  case "$arg" in *cairo*|*pangocairo*|vterm|vterm03) exit 1;; esac
done
exec pkg-config "$@"
PCW
    chmod +x "$pc_wrap"

    : >"$remote_root/logs/system-configure.log"
    run_logged "$remote_root/logs/system-configure.log" \\
        env PKG_CONFIG="$pc_wrap" autoreconf -fi
    run_logged "$remote_root/logs/system-configure.log" \\
        env CC="$cc_wrapped" PKG_CONFIG="$pc_wrap" \\
            ./configure --prefix="$system_build/install" --without-gpm
    : >"$remote_root/logs/system-build.log"
    run_logged "$remote_root/logs/system-build.log" \\
        env PKG_CONFIG="$pc_wrap" make -j{q(args.jobs)}
    # The X11 frontend is selected from argv[0]; the build emits the single
    # `we` binary and the install step is what normally adds the aliases.
    ln -sf we "$system_build/source/xwpe"
    ln -sf we "$system_build/source/xwe"
) &
system_pid=$!

compat_status=0
wait "$compat_pid" || compat_status=$?
system_status=0
wait "$system_pid" || system_status=$?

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

test -x "$system_build/source/we" || {{
    echo "missing system xwpe binary" >&2
    exit 1
}}
test -x "$repo/build/xwpe/source/we" || {{
    echo "missing compat xwpe binary" >&2
    exit 1
}}

rm -f "/tmp/.X{q(args.display)}-lock" "/tmp/.X{compat_display_num}-lock"
# Pin the X server to 96 DPI to match the compat side's 96-DPI parity so the
# two fonts are requested at the same point size. The native Xft path still
# picks a slightly taller line box than the SDL_ttf path, so the two
# File-Managers do not line up pixel for pixel; the diff thresholds are set
# wide enough (see mk/xwpe.mk) to absorb that structural line-height gap
# while still catching gross rendering regressions.
Xvfb "$display" -screen 0 {q(args.geometry)} -dpi 96 >"$remote_root/xvfb-system.log" 2>&1 &
xvfb_pid=$!
Xvfb "$compat_display" -screen 0 {q(args.geometry)} -dpi 96 >"$remote_root/xvfb-compat.log" 2>&1 &
compat_xvfb_pid=$!
trap 'kill "$xvfb_pid" "$compat_xvfb_pid" >/dev/null 2>&1 || true' EXIT

# Wait for each Xvfb to accept connections rather than sleeping a fixed
# second; a loaded runner can take longer and race the first launch.
{WAIT_FOR_DISPLAY_SH}
wait_for_display "$display" "$xvfb_pid"
wait_for_display "$compat_display" "$compat_xvfb_pid"

system_cap_log="$remote_root/logs/system-capture.log"
compat_cap_log="$remote_root/logs/compat-capture.log"
: >"$system_cap_log"
: >"$compat_cap_log"
echo "xwpe differential: diffing File-Manager startup" >&2

(
    set -e
    export DISPLAY="$display"
    capture_xwpe system-startup \\
        "$system_build/source/xwpe" \\
        "$fm_fixture" \\
        xwpe-startup-differential \\
        "" \\
        "$system_logs" \\
        "$system_screens" \\
        xdotool
) >"$system_cap_log" 2>&1 &
system_cap_pid=$!

(
    set -e
    export DISPLAY="$compat_display"
    capture_xwpe compat-startup \\
        "$repo/build/xwpe/source/xwpe" \\
        "$fm_fixture" \\
        xwpe-startup-differential \\
        "$repo/build:$repo/build/xwpe/lib-aliases" \\
        "$compat_logs" \\
        "$compat_screens" \\
        internal
) >"$compat_cap_log" 2>&1 &
compat_cap_pid=$!

{CAPTURE_FINISH_SH}"""


if __name__ == "__main__":
    differential.main(
        "xwpe",
        (
            "Build xwpe on a Linux SSH host against system libX11 and "
            "libx11-compat, capture the File-Manager startup, and compare output."
        ),
        remote_script,
    )
