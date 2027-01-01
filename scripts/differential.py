"""Shared plumbing for the run-*-differential-tests.py drivers.

Every downstream workload drives the same double-build-and-compare pipeline:
rsync the tree to a remote (or stage it locally), run a build/capture shell
payload over SSH, then pull the screenshots back and diff them here. Only the
per-workload build steps and capture scripts differ, so a fix to transport,
staging or comparison lands for every driver at once.

A driver supplies only its shell payload and its own flags; main() below owns
the common flags, their precedence, and the run / fetch / compare / exit flow.
Calibration knobs (display, thresholds, capture region) have no defaults here:
mk/*.mk is their single source and make passes every one of them, so a driver
can never drift from the calibration the Makefile documents.
"""

import argparse
import os
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def run(cmd, *, cwd=ROOT, env=None, input_text=None):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run(cmd, cwd=cwd, env=env, input=input_text, text=True, check=True)


def rsync(src, dest, *, extra_args=None):
    cmd = ["rsync", "-a", "--delete"]
    if extra_args:
        cmd.extend(extra_args)
    cmd.extend([str(src), str(dest)])
    run(cmd)


def ssh(remote, script):
    run(["ssh", remote, "sh", "-s"], input_text=script)


def require_remote(args):
    """Return the SSH host for a remote run, or exit if none was named.

    No host is built in: set DIFF_REMOTE (or the per-app PREFIX_DIFF_REMOTE,
    or --remote) to an ssh destination, or run with --local.
    """
    if not args.remote:
        sys.exit(
            "differential: no remote host; set DIFF_REMOTE to an ssh "
            "destination, pass --remote, or run with --local"
        )
    return args.remote


# Build selectors carried into the payload, with the value used when the
# caller sets none (None: leave the payload's own default).
FORWARDED_ENV = {"DIFF_CC": None, "SDL_BACKEND": "sdl2"}


def execute(args, script):
    """Run a build/capture/compare shell payload locally or via SSH.

    Forward the caller's build selectors into the payload so they reach the
    generated script in both local and SSH runs; a bare `ssh remote sh -s`
    would otherwise resolve them against the remote environment, which does
    not carry them. DIFF_CC picks the compiler. SDL_BACKEND picks the compat
    library's SDL backend and defaults to sdl2, the backend CI builds: a Linux
    host with SDL3 headers would otherwise auto-select sdl3, whose direct
    libSDL3 link pulls in the host libX11 and leaves SDL with no video device.
    """
    for name, fallback in FORWARDED_ENV.items():
        value = os.environ.get(name) or fallback
        if value:
            script = f"export {name}={shlex.quote(value)}\n" + script
    if args.local:
        run(["sh", "-s"], input_text=script)
    else:
        ssh(require_remote(args), script)


def remote_uri(args, path):
    """Format a path for rsync; local mode strips the remote: prefix."""
    return str(path) if args.local else f"{require_remote(args)}:{path}"


def q(value):
    return shlex.quote(str(value))


# Xvfb readiness probe shared by the drivers that stand up two servers and
# capture from both. A fixed sleep races the first client launch and the
# xdotool query against a display that is not yet listening, surfacing as a
# spurious capture timeout; probe with xdotool (already a hard dependency in
# the capture package set, unlike xdpyinfo) and fail fast if an Xvfb died on a
# stale display lock. Injected into a driver f-string remote script via
# {WAIT_FOR_DISPLAY_SH}, so it carries single braces rather than the doubled
# f-string form.
WAIT_FOR_DISPLAY_SH = """wait_for_display() {
    target=$1
    server_pid=$2
    waited=0
    while [ "$waited" -lt 100 ]; do
        if ! kill -0 "$server_pid" 2>/dev/null; then
            echo "Xvfb for $target exited before accepting connections" >&2
            return 1
        fi
        if DISPLAY="$target" xdotool getdisplaygeometry >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    echo "Xvfb for $target did not become ready within 10s" >&2
    return 1
}"""

# Body of the quoted heredoc a replay capture pipes to python3: copy each
# screenshot a replay run recorded into the shared screen directory under
# the replay's name, and append its rows to the side's results.tsv. Called
# as python3 - SRC_RESULTS DEST_RESULTS PREFIX SCREEN_DIR. Injected verbatim
# into a driver f-string (single braces).
MERGE_REPLAY_RESULTS_PY = r"""import csv
import shutil
import sys
from pathlib import Path

src_results = Path(sys.argv[1])
dest_results = Path(sys.argv[2])
prefix = sys.argv[3]
screen_dir = Path(sys.argv[4])

with src_results.open(newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))

for row in rows:
    screenshot = row.get("screenshot") or ""
    if not screenshot:
        continue
    src = Path(screenshot)
    dest = screen_dir / f"{prefix}-{src.name}"
    shutil.copy2(src, dest)
    row["screenshot"] = str(dest)

write_header = not dest_results.exists()
with dest_results.open("a", newline="") as f:
    fields = ["status", "relative_path", "screenshot", "detail"]
    writer = csv.DictWriter(f, fieldnames=fields, delimiter="\t")
    if write_header:
        writer.writeheader()
    for row in rows:
        writer.writerow({field: row.get(field, "") for field in fields})"""

# Tail of every two-display capture: wait for both capture jobs, stage the
# Xvfb logs and any partial replay traces into $remote_root/logs so the
# artifact upload picks them up either way, report each failed side with
# the end of its log, and exit with the first failure. Expects
# $system_cap_pid, $compat_cap_pid, $system_cap_log and $compat_cap_log.
# Injected verbatim like WAIT_FOR_DISPLAY_SH (single braces).
CAPTURE_FINISH_SH = """system_cap_status=0
wait "$system_cap_pid" || system_cap_status=$?
compat_cap_status=0
wait "$compat_cap_pid" || compat_cap_status=$?

# Stage Xvfb logs and any partial replay traces into $remote_root/logs
# so the artifact upload picks them up regardless of capture success.
for replay_dir in "$remote_root"/replay-*; do
    [ -d "$replay_dir" ] || continue
    cp -r "$replay_dir" "$remote_root/logs/$(basename "$replay_dir")" 2>/dev/null || true
done
cp "$remote_root"/xvfb-*.log "$remote_root/logs/" 2>/dev/null || true

if [ "$system_cap_status" -ne 0 ]; then
    echo "system screenshot capture failed (exit $system_cap_status); see $system_cap_log" >&2
    tail -60 "$system_cap_log" >&2 || true
fi
if [ "$compat_cap_status" -ne 0 ]; then
    echo "compat screenshot capture failed (exit $compat_cap_status); see $compat_cap_log" >&2
    tail -60 "$compat_cap_log" >&2 || true
fi
[ "$system_cap_status" -eq 0 ] || exit "$system_cap_status"
[ "$compat_cap_status" -eq 0 ] || exit "$compat_cap_status"
"""

# Modern clang (16+) and gcc (14+) promote the C99-removal diagnostics to
# errors by default. Pre-C99 application sources (mosaic's libwww2, xcircuit's
# Xw widgets, xwpe) only compile once these are silenced. Use the plain -Wno-
# (disable) spelling, not -Wno-error=: gcc hard-errors on an unknown
# -Wno-error=<name> but silently ignores an unknown -Wno-<name>, and the
# leading -Wno-unknown-warning-option keeps clang quiet about names it does not
# know. That lets one flag string cover gcc-13, gcc-14 and clang without
# branching on the compiler (e.g. return-mismatch is gcc-14/clang-only,
# deprecated-non-prototype is clang-only).
# -std=gnu17: gcc 15 defaults to C23, where f() declares no parameters and the
# K&R declarations these apps rely on become hard errors.
LEGACY_CC_FLAGS = (
    "-std=gnu17 -Wno-unknown-warning-option "
    "-Wno-implicit-int -Wno-implicit-function-declaration "
    "-Wno-return-type -Wno-return-mismatch -Wno-int-conversion "
    "-Wno-incompatible-pointer-types -Wno-deprecated-non-prototype"
)


def compiler_setup_sh(*, legacy=False, source_date_epoch=False):
    """Shell that resolves the app-build C compiler into $cc_wrapped.

    Emitted verbatim into a runner's build script (single braces, like
    WAIT_FOR_DISPLAY_SH). DIFF_CC overrides the default gcc so the docker
    runs build with clang; ccache is fronted via PATH when present.

    legacy=True wraps the compiler in $remote_root/bin/cc-legacy so a modern
    compiler's C99-removal errors drop to warnings, the dialect is pinned to
    gnu17 rather than C23, and pre-C99 sources still build (codegen unchanged). This keeps ancient apps buildable under a bare
    `make check-differential-<app> DIFF_CC=clang`, not just via the docker
    image's own wrapper. source_date_epoch=True supplies a valid
    SOURCE_DATE_EPOCH for builds (e.g. xwpe) that derive one from `git log` in a
    git-less source copy, which clang rejects when empty. Requires $remote_root.
    """
    lines = [
        "# Resolve the app-build compiler ($cc_wrapped); DIFF_CC overrides gcc.",
        "# ccache fronts it via PATH to reuse the CI object cache.",
        "if command -v ccache >/dev/null 2>&1; then",
        "    if [ -d /usr/lib/ccache ]; then",
        '        export PATH="/usr/lib/ccache:$PATH"',
        "    fi",
        '    export CCACHE_DIR="${CCACHE_DIR:-$HOME/.cache/ccache}"',
        "fi",
    ]
    if source_date_epoch:
        lines.append('export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1704067200}"')
    if legacy:
        # Quoted heredoc: the wrapper body is written verbatim and resolves
        # DIFF_CC at run time (it is exported through the whole make chain), so
        # a DIFF_CC value with shell-special characters cannot be expanded or
        # executed while the wrapper is being generated.
        lines += [
            'mkdir -p "$remote_root/bin"',
            "cat > \"$remote_root/bin/cc-legacy\" <<'LEGACYEOF'",
            "#!/bin/sh",
            f'exec "${{DIFF_CC:-gcc}}" {LEGACY_CC_FLAGS} "$@"',
            "LEGACYEOF",
            'chmod +x "$remote_root/bin/cc-legacy"',
            'cc_wrapped="$remote_root/bin/cc-legacy"',
        ]
    else:
        lines.append('cc_wrapped="${DIFF_CC:-gcc}"')
    return "\n".join(lines)


# Shell helper: abort with a clear message when a required command is missing.
# Emitted verbatim into a runner's build script (single braces).
NEED_SH = """need() {
    command -v "$1" >/dev/null 2>&1 || {
        echo "missing required command: $1" >&2
        exit 127
    }
}"""


def run_logged_sh(tail_lines=60):
    """Shell helper `run_logged LOG CMD...` that appends a command's output to
    LOG and, on failure, prints the last tail_lines of LOG and exits with the
    command's status. Emitted verbatim into a runner's build script."""
    return f"""run_logged() {{
    log=$1
    shift
    if "$@" >>"$log" 2>&1; then
        return 0
    else
        # Capture $? inside the else branch: after `fi` the if-statement's own
        # status is 0 when no branch ran (POSIX), which would mask the failure
        # if read on the line below.
        status=$?
        echo "FAIL $*; see $log" >&2
        tail -{tail_lines} "$log" >&2 || true
        exit "$status"
    fi
}}"""


def compare(args, system_dir, compat_dir, out_root, *, extra_args=None):
    """Run compare-motif-reference.py over captured system vs compat screenshots.

    Shared by every runner; extra_args injects per-app flags (motif passes the
    --allow-diff ceilings) ahead of --top.
    """
    cmd = [
        sys.executable,
        "scripts/compare-motif-reference.py",
        "--skip-local",
        "--skip-remote",
        "--local-dir",
        str(compat_dir),
        "--ref-dir",
        str(system_dir),
        "--diff-dir",
        str(out_root / "diff"),
        "--report",
        str(out_root / "report.tsv"),
        "--junit",
        str(out_root / "junit.xml"),
        "--local-results",
        str(out_root / "logs" / "compat" / "results.tsv"),
        "--ref-results",
        str(out_root / "logs" / "system" / "results.tsv"),
        "--mae-threshold",
        str(args.mae_threshold),
        "--changed-threshold",
        str(args.changed_threshold),
        *(extra_args or []),
        "--top",
        str(args.top),
    ]
    run(cmd)


def default_remote(name):
    """Per-app remote override, else the shared DIFF_REMOTE, else empty."""
    return parse_env_default(name, os.environ.get("DIFF_REMOTE", ""))


def parse_env_default(name, default):
    value = os.environ.get(name)
    if value is None or value == "":
        return default
    return value


def parse_env_bool(name, default=False):
    value = os.environ.get(name)
    if value is None or value == "":
        return default
    return value.lower() in ("1", "yes", "true", "on")


def check_local_paths(out_root, remote_root, reference_dir=None):
    """Reject --remote-root values that fetch_results would delete.

    fetch_results() rmtrees out_root/{system,compat,logs,diff} (and the
    optional reference_dir) before rsyncing from remote_root/{screens/system,
    screens/compat,logs}; the local compare rebuilds diff. If remote_root
    equals out_root, equals reference_dir, or lives inside one of those
    subdirectories, the rmtree wipes the staging tree before rsync can read
    from it.
    """
    out_root = Path(out_root).resolve()
    remote_root = Path(remote_root).resolve()

    if remote_root == out_root:
        raise ValueError(
            "--remote-root cannot equal --out-root in local mode; "
            "fetch_results would delete out_root/logs and out_root/diff "
            "before rsync."
        )

    forbidden = [out_root / name for name in ("system", "compat", "logs", "diff")]
    if reference_dir is not None:
        ref = Path(reference_dir).resolve()
        if ref == remote_root:
            raise ValueError(
                "--remote-root cannot equal --reference-dir in local mode; "
                "fetch_results would delete reference_dir before rsync."
            )
        forbidden.append(ref)

    for dest in forbidden:
        try:
            remote_root.relative_to(dest)
        except ValueError:
            continue
        raise ValueError(
            f"--remote-root {remote_root} lives inside fetch destination "
            f"{dest}; fetch_results would delete the staging tree before "
            f"rsync. Pick a remote_root outside out_root/{{system,compat,"
            f"logs,diff}} and outside --reference-dir."
        )


def sync_repo(args, *, extra_excludes=None):
    if args.local:
        Path(args.remote_root).mkdir(parents=True, exist_ok=True)
        return str(ROOT)
    remote_repo = f"{args.remote_root}/repo"
    require_remote(args)
    run(["ssh", args.remote, "mkdir", "-p", "--", q(args.remote_root)])
    # Build output and local agent worktrees never help a remote build, and the
    # worktrees alone can outweigh the source tree many times over.
    excludes = ["--exclude", "/build/", "--exclude", "/.claude/"]
    for pattern in extra_excludes or ():
        excludes.extend(["--exclude", pattern])
    rsync("./", f"{args.remote}:{remote_repo}/", extra_args=excludes)
    upstream_cache = ROOT / "build" / "upstream" / ".cache"
    if upstream_cache.exists():
        run(
            [
                "ssh",
                args.remote,
                "mkdir",
                "-p",
                "--",
                q(f"{remote_repo}/build/upstream/.cache"),
            ]
        )
        rsync(
            f"{upstream_cache}/", f"{args.remote}:{remote_repo}/build/upstream/.cache/"
        )
    return remote_repo


def fetch_results(args):
    out_root = args.out_root
    system_dir = out_root / "system"
    compat_dir = out_root / "compat"
    log_dir = out_root / "logs"
    diff_dir = out_root / "diff"
    out_root.mkdir(parents=True, exist_ok=True)
    for path in (system_dir, compat_dir, log_dir, diff_dir):
        if path.exists():
            shutil.rmtree(path)
        path.mkdir(parents=True)

    rsync(remote_uri(args, f"{args.remote_root}/screens/system/"), system_dir)
    rsync(remote_uri(args, f"{args.remote_root}/screens/compat/"), compat_dir)
    rsync(remote_uri(args, f"{args.remote_root}/logs/"), log_dir)
    reference_dir = getattr(args, "reference_dir", None)
    if reference_dir is not None:
        reference_dir = Path(reference_dir)
        if reference_dir.exists():
            shutil.rmtree(reference_dir)
        reference_dir.mkdir(parents=True)
        rsync(remote_uri(args, f"{args.remote_root}/screens/system/"), reference_dir)
    return system_dir, compat_dir, out_root


def add_knob(parser, flag, name, **kwargs):
    """Add a flag that defaults to the PREFIX_DIFF_* value make passes, or None
    when run outside make."""
    parser.add_argument(flag, default=parse_env_default(name, None), **kwargs)


def main(
    stem,
    description,
    remote_script,
    *,
    region=True,
    add_arguments=None,
    check_arguments=None,
    compare_args=None,
    sync_excludes=None,
):
    """Parse the shared flags, run the payload, fetch results and compare.

    stem names the PREFIX (upper case) and the default remote root. Every
    comparison runs on this host after the fetch, so local and SSH runs share
    one compare path. A driver adds its own flags through add_arguments,
    validates them in check_arguments(parser, args), and may append
    compare-motif-reference.py flags through compare_args(args).
    """
    prefix = stem.upper()
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("--remote", default=default_remote(f"{prefix}_DIFF_REMOTE"))
    parser.add_argument(
        "--remote-root",
        default=parse_env_default(f"{prefix}_DIFF_REMOTE_ROOT", None),
        help="staging directory; defaults to out_root/_work locally, "
        f"/tmp/libx11-compat-{stem}-differential over SSH",
    )
    add_knob(parser, "--display", f"{prefix}_DIFF_DISPLAY")
    parser.add_argument(
        "--geometry",
        default=parse_env_default(f"{prefix}_DIFF_GEOMETRY", "1280x1024x24"),
    )
    parser.add_argument(
        "--jobs",
        default=parse_env_default(f"{prefix}_DIFF_JOBS", os.environ.get("JOBS", "1")),
    )
    if region:
        add_knob(parser, "--screenshot-region", f"{prefix}_DIFF_SCREENSHOT_REGION")
    parser.add_argument(
        "--clean", action="store_true", help="also rebuild the system-side tree"
    )
    parser.add_argument(
        "--install-deps",
        action="store_true",
        help="install the Ubuntu packages the payload needs via sudo apt-get",
    )
    parser.add_argument(
        "--local",
        action="store_true",
        default=parse_env_bool(f"{prefix}_DIFF_LOCAL"),
        help="run the pipeline on this host instead of over SSH (the CI path)",
    )
    add_knob(parser, "--mae-threshold", f"{prefix}_DIFF_MAE_THRESHOLD", type=float)
    add_knob(
        parser, "--changed-threshold", f"{prefix}_DIFF_CHANGED_THRESHOLD", type=float
    )
    parser.add_argument(
        "--top", type=int, default=int(parse_env_default(f"{prefix}_DIFF_TOP", "12"))
    )
    parser.add_argument(
        "--out-root",
        type=Path,
        default=Path(
            parse_env_default(
                f"{prefix}_DIFF_OUT_ROOT", ROOT / "build" / f"{stem}-differential"
            )
        ),
        help="local artifact directory for screenshots, diffs, TSV, and JUnit",
    )
    if add_arguments:
        add_arguments(parser)
    args = parser.parse_args()

    knobs = ["display", "mae_threshold", "changed_threshold"]
    if region:
        knobs.append("screenshot_region")
    missing = [k for k in knobs if getattr(args, k) is None]
    if missing:
        flags = ", ".join("--" + k.replace("_", "-") for k in missing)
        parser.error(
            f"{flags} not set: run through make check-differential-*, which "
            f"passes the calibration from mk/, or give them explicitly"
        )
    if not re.fullmatch(r"\d+", args.display):
        parser.error("--display must be a numeric X display index")
    if not re.fullmatch(r"[1-9]\d*", str(args.jobs)):
        parser.error("--jobs must be a positive integer")
    if region and not re.fullmatch(r"\d+,\d+,\d+,\d+", args.screenshot_region):
        parser.error("--screenshot-region must use x,y,width,height")
    if check_arguments:
        check_arguments(parser, args)

    if args.remote_root is None:
        args.remote_root = (
            str(args.out_root / "_work")
            if args.local
            else f"/tmp/libx11-compat-{stem}-differential"
        )
    if args.local:
        # The payload writes under remote_root and fetch_results then clears
        # the matching out_root subdirs: reject an overlap that would delete
        # the staging tree.
        try:
            check_local_paths(
                args.out_root,
                Path(args.remote_root),
                reference_dir=getattr(args, "reference_dir", None),
            )
        except ValueError as error:
            parser.error(str(error))

    remote_repo = sync_repo(args, extra_excludes=sync_excludes)
    remote_status = compare_status = 0
    try:
        execute(args, remote_script(args, remote_repo))
    except subprocess.CalledProcessError as error:
        remote_status = error.returncode

    try:
        system_dir, compat_dir, out_root = fetch_results(args)
    except subprocess.CalledProcessError as error:
        print(
            f"warning: result fetch failed (exit {error.returncode})", file=sys.stderr
        )
        sys.exit(remote_status or error.returncode)

    # Compare even after a payload failure: the report over whatever was
    # captured is the most useful artifact. The payload's status still wins.
    try:
        compare(
            args,
            system_dir,
            compat_dir,
            out_root,
            extra_args=compare_args(args) if compare_args else None,
        )
    except subprocess.CalledProcessError as error:
        compare_status = error.returncode
    sys.exit(remote_status or compare_status)
