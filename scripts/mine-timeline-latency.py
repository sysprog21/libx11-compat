#!/usr/bin/env python3
"""Extract latency spans from a libx11-compat timeline JSONL.

Spans:
  menu_open_ms      ButtonPress -> first MapNotify after it
  scroll_settle_ms  ButtonPress -> first Present after it
  dialog_open_ms    ConfigureNotify -> first Present after it
  keyboard_settle_ms KeyPress -> first Present after it

Each span emits a list of all observations and the median / p95. Designed
to be CI-friendly: comparing one JSON output against a per-driver baseline
under tests/ui/baselines/ flags a regression only when both relative delta
> 25% and absolute delta > 50 ms (configurable via --rel / --abs / --floor).
"""

import argparse
import json
import sys
from pathlib import Path

# python -I drops the script directory, and the budget module lives there.
sys.path.insert(0, str(Path(__file__).resolve().parent))

# The budget arithmetic is shared with the benchmark gate.
from perf_budget import gate, percentile  # noqa: E402

SPAN_DEFS = [
    ("menu_open_ms", "ButtonPress", "MapNotify"),
    ("scroll_settle_ms", "ButtonPress", "Present"),
    ("dialog_open_ms", "ConfigureNotify", "Present"),
    ("keyboard_settle_ms", "KeyPress", "Present"),
]


def load_records(path):
    records = []
    with path.open() as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                record = json.loads(line)
            except json.JSONDecodeError:
                continue
            if "t_ms" in record and "kind" in record:
                records.append(record)
    return records


def extract_spans(records, anchor_kind, target_kind, max_window_ms):
    """Match each anchor to the first target in [anchor, anchor+window].

    A target in the anchor's own millisecond counts only if it follows the
    anchor in the file: a map that came first belongs to an earlier input. A
    target is consumed by at most one anchor so a bursty present after a
    single press doesn't inflate every later press's reported latency.
    """
    spans = []
    target_idx = 0
    targets = [(i, r) for i, r in enumerate(records) if r.get("kind") == target_kind]
    for position, record in enumerate(records):
        if record.get("kind") != anchor_kind:
            continue
        anchor_t = record["t_ms"]
        deadline = anchor_t + max_window_ms
        while target_idx < len(targets) and (
            targets[target_idx][1]["t_ms"] < anchor_t
            or (
                targets[target_idx][1]["t_ms"] == anchor_t
                and targets[target_idx][0] < position
            )
        ):
            target_idx += 1
        if target_idx >= len(targets):
            break
        target = targets[target_idx][1]
        if target["t_ms"] > deadline:
            continue
        spans.append(target["t_ms"] - anchor_t)
        target_idx += 1
    return spans


INPUT_KINDS = ("ButtonPress", "KeyPress")


def extract_present_intervals(records, max_window_ms):
    """Gaps between consecutive Present records of one window, per input.

    An input opens a sample window that the next input, or max_window_ms after
    it, closes. Inside it, the presents of each window are paired with the
    previous present of the same window; nothing pairs across two inputs or
    across two windows, and a present after the deadline is not counted.
    Records that share a millisecond keep their order in the file.
    """
    gaps = []
    start = None
    last = {}
    for record in sorted(records, key=lambda r: r["t_ms"]):
        kind = record.get("kind")
        t = record["t_ms"]
        if kind in INPUT_KINDS:
            start = t
            last = {}
        elif kind == "Present" and start is not None and t <= start + max_window_ms:
            window = record.get("window")
            if window in last:
                gaps.append(t - last[window])
            last[window] = t
    return gaps


def print_table(summary):
    """One line per span: how many observations, their median and p95."""
    print(f"{'span':<22}{'count':>6}{'median_ms':>12}{'p95_ms':>12}")
    for name, entry in summary.items():
        median = entry.get("median_ms")
        p95 = entry.get("p95_ms")
        print(
            f"{name:<22}{entry.get('count', 0):>6}"
            f"{'-' if median is None else format(median, '.1f'):>12}"
            f"{'-' if p95 is None else format(p95, '.1f'):>12}"
        )


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("timeline", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--baseline",
        type=Path,
        default=None,
        help="JSON file with prior medians; missing keys ignored.",
    )
    parser.add_argument("--window-ms", type=int, default=2000)
    parser.add_argument(
        "--rel",
        type=float,
        default=0.25,
        help="relative regression budget (default 25%%).",
    )
    parser.add_argument(
        "--abs",
        dest="absolute",
        type=float,
        default=50.0,
        help="absolute regression budget in ms (default 50 ms).",
    )
    parser.add_argument(
        "--floor",
        type=float,
        default=5.0,
        help="ignore observations below this (ms).",
    )
    parser.add_argument(
        "--require-span",
        action="append",
        default=[],
        metavar="NAME",
        help="fail when this span has no observations (repeatable).",
    )
    parser.add_argument(
        "--advisory",
        action="store_true",
        help="report timing regressions without failing; a required span with no\n        observations still fails.",
    )
    args = parser.parse_args(argv)

    records = load_records(args.timeline)
    summary = {}
    for name, anchor, target in SPAN_DEFS:
        spans = extract_spans(records, anchor, target, args.window_ms)
        if spans:
            summary[name] = {
                "count": len(spans),
                "median_ms": percentile(spans, 50),
                "p95_ms": percentile(spans, 95),
                "min_ms": min(spans),
                "max_ms": max(spans),
                "samples_ms": spans,
            }
        else:
            summary[name] = {
                "count": 0,
                "median_ms": None,
                "p95_ms": None,
                "min_ms": None,
                "max_ms": None,
                "samples_ms": [],
            }
    gaps = extract_present_intervals(records, args.window_ms)
    summary["present_interval_ms"] = {
        "count": len(gaps),
        "median_ms": percentile(gaps, 50),
        "p95_ms": percentile(gaps, 95),
    }
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(summary, indent=2) + "\n")

    print_table(summary)

    missing = [
        f"required span {name} has no observations"
        for name in args.require_span
        if summary.get(name, {}).get("count", 0) == 0
    ]
    failures = []
    if args.baseline is None:
        pass
    elif not args.baseline.exists():
        print(
            f"baseline {args.baseline} not present; emitting summary only",
            file=sys.stderr,
        )
    else:
        with args.baseline.open() as f:
            baseline = json.load(f)
        for name in summary:
            observed = summary[name].get("median_ms")
            if name not in baseline:
                continue
            baseline_value = baseline[name].get("median_ms")
            msg = gate(
                name, baseline_value, observed, args.rel, args.absolute, args.floor
            )
            if msg:
                failures.append(f"latency regression: {msg}")
    # A span with no observations means the scenario measured nothing, so it
    # fails even when timing is only advisory.
    for msg in missing:
        print(f"FAIL: {msg}", file=sys.stderr)
    for msg in failures:
        label = "advisory" if args.advisory else "FAIL"
        print(f"{label}: {msg}", file=sys.stderr)
    return 1 if missing or (failures and not args.advisory) else 0


if __name__ == "__main__":
    sys.exit(main())
