#!/bin/sh
# Headless one-shot render of a GLX client through libx11-compat: drive the
# replay engine to wait, snapshot the composited window, and close.
#
# Provider-agnostic: the caller selects the GL/EGL provider by exporting
# LIBX11_COMPAT_EGL (and EGL_PLATFORM if the provider needs it, e.g. surfaceless
# Mesa) plus GLX_EXTRA_LIBS for any extra loader directories. This script only
# adds build/ to the loader path, the headless SDL driver, the replay, and a
# watchdog. On Linux it runs under Xvfb when there is no DISPLAY.
#
# Usage: glx-snapshot.sh <binary> <out.png>
#
# Env:
#   GLX_EXTRA_LIBS                 extra colon-separated loader dirs (e.g. ANGLE)
#   GLX_SNAPSHOT_SECONDS           watchdog ceiling in seconds (default 14)
#   GLX_SNAPSHOT_EXIT_KEYCODE      key the demo handles as a clean exit
#   GLX_SNAPSHOT_RENDERER_PATTERN  extended regex required in the demo log
set -eu

demo=${1:?usage: glx-snapshot.sh <binary> <out.png>}
shot=${2:?usage: glx-snapshot.sh <binary> <out.png>}
out=${OUT:-build}
case "$out" in /*) ;; *) out="$PWD/$out" ;; esac
seconds=${GLX_SNAPSHOT_SECONDS:-14}
extra=${GLX_EXTRA_LIBS:-}
exit_key=${GLX_SNAPSHOT_EXIT_KEYCODE:-}
renderer=${GLX_SNAPSHOT_RENDERER_PATTERN:-}
log="$shot.log"
if [ -n "$renderer" ]; then
    export LIBX11_COMPAT_GL_RENDERER_LOG=1
fi

[ -x "$demo" ] || {
    echo "missing $demo" >&2
    exit 1
}

libpath="$out${extra:+:$extra}"
case "$(uname -s)" in
    Darwin)
        export DYLD_LIBRARY_PATH="$libpath${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
        export SDL_VIDEODRIVER=dummy
        ;;
    Linux)
        if [ -z "${DISPLAY:-}" ]; then
            command -v xvfb-run >/dev/null 2>&1 || {
                echo "no DISPLAY and no xvfb-run" >&2
                exit 1
            }
            exec xvfb-run -a "$0" "$demo" "$shot"
        fi
        export LD_LIBRARY_PATH="$libpath${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
        ;;
    *)
        echo "unsupported OS: $(uname -s)" >&2
        exit 1
        ;;
esac

# Wait this long (replay-engine milliseconds) before snapshotting, to let the
# first frame render and composite. Configurable because a heavier client on a
# slow/loaded host (Motif GLw + gl4es first-frame shader compile under llvmpipe
# on a shared CI runner) can take longer than a bare demo to paint its first
# frame; an under-delay reads back a blank window. Default suits the light mesa
# demos.
delay_ms=${GLX_SNAPSHOT_DELAY_MS:-1800}

# Both are fed to shell arithmetic below, so a non-integer (a typo, or stray
# units like "4s") would abort the script with a cryptic arithmetic error or, if
# it parsed to 0, silently drop the delay and read back a blank window. Reject
# anything non-numeric back to the default with a warning instead.
case "$delay_ms" in
    '' | *[!0-9]*)
        echo "glx-snapshot: ignoring non-integer GLX_SNAPSHOT_DELAY_MS=$delay_ms" >&2
        delay_ms=1800
        ;;
esac
case "$seconds" in
    '' | *[!0-9]*)
        echo "glx-snapshot: ignoring non-integer GLX_SNAPSHOT_SECONDS=$seconds" >&2
        seconds=14
        ;;
esac

# A keycode is replayed verbatim, so a non-integer would be dropped by the
# replay parser and leave the run to the full watchdog.
case "$exit_key" in
    *[!0-9]*)
        echo "glx-snapshot: GLX_SNAPSHOT_EXIT_KEYCODE must be an integer, got $exit_key" >&2
        exit 2
        ;;
esac

# The watchdog below (seconds) kills the demo after this many seconds. It must
# outlast the snapshot delay plus the trailing "delay 200" and some processing
# margin, or the process dies before the replay ever reaches the snapshot
# command and the run fails with an empty output for no obvious reason. Raise
# the watchdog floor from the delay so widening GLX_SNAPSHOT_DELAY_MS alone
# cannot foot-gun a premature kill; an explicit GLX_SNAPSHOT_SECONDS still wins
# when it is larger.
min_seconds=$(((delay_ms + 200) / 1000 + 5))
[ "$seconds" -ge "$min_seconds" ] || seconds=$min_seconds

replay_dir=$(mktemp -d "${TMPDIR:-/tmp}/glx-snapshot.XXXXXX")
replay="$replay_dir/snapshot.replay"
trap 'rm -rf "$replay_dir"' EXIT
cat >"$replay" <<EOF
delay $delay_ms
snapshot $shot
delay 200
EOF
if [ -n "$exit_key" ]; then
    printf 'key %s press\n' "$exit_key" >>"$replay"
else
    printf 'close latest\n' >>"$replay"
fi
export LIBX11_COMPAT_REPLAY="$replay"

# Apply any caller-supplied preload (the gl4es desktop-GL interposer for Motif
# GLw; empty for the statically-linked mesa demos) to the demo process only, so
# it never taints the shell helpers. xvfb-run wraps this script on Linux,
# leaving the watchdog with the demo PID and cleaning up Xvfb after it returns.
rm -f "$shot"
if [ -n "${GLX_DEMO_PRELOAD:-}" ]; then
    env "LD_PRELOAD=$GLX_DEMO_PRELOAD" "$demo" \
        >"$log" 2>&1 &
else
    "$demo" >"$log" 2>&1 &
fi
pid=$!

i=0
while [ "$i" -lt "$seconds" ]; do
    kill -0 "$pid" 2>/dev/null || break
    sleep 1
    i=$((i + 1))
done
if [ "$i" -eq "$seconds" ]; then
    kill -9 "$pid" 2>/dev/null || true
fi
status=0
wait "$pid" 2>/dev/null || status=$?

[ -s "$shot" ] || {
    echo "FAIL: no snapshot from $demo; see $log" >&2
    exit 1
}
if { [ -n "$exit_key" ] || [ -n "$renderer" ]; } && [ "$status" -ne 0 ]; then
    echo "FAIL: $demo did not exit cleanly (status $status); see $log" >&2
    exit 1
fi
if [ -n "$renderer" ] && ! grep -E -e "^GLX snapshot renderer: $renderer" "$log"; then
    echo "FAIL: renderer did not match $renderer; see $log" >&2
    exit 1
fi
echo "snapshot: $shot"
