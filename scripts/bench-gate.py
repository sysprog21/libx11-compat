#!/usr/bin/env python3
"""Compare benchmark samples with a baseline of the same configuration.

    bench-gate.py BASELINE.json SAMPLE.json [SAMPLE.json ...]

A sample file is {"key": {...}, "cases": [{"case_id", "elapsed_ns",
"operations"}, ...]} from one run of `bench-paths --json`, wrapped with the
key that says where it ran. Several samples are independent runs. The
baseline is {"key": {...}, "cases": {case_id: {"median_ns_per_op": m,
"samples_ns_per_op": [...]}}}. Medians of time per operation are compared, so a
case that does a different amount of work is still comparable.

Exit 0 when within budget, 1 on a regression, 2 when the keys differ or a file
is not usable. `--emit-baseline` prints a baseline from the samples instead.
"""

import argparse
import json
import math
import sys
from pathlib import Path

# python -I drops the script directory, and the budget module lives there.
sys.path.insert(0, str(Path(__file__).resolve().parent))

import perf_budget as budget  # noqa: E402

KEY_FIELDS = ("os", "arch", "runner_image", "sdl_backend")


class GateError(Exception):
    pass


def load(path):
    try:
        data = json.loads(Path(path).read_text())
    except (OSError, ValueError) as err:
        raise GateError(f"{path}: {err}")
    if not isinstance(data, dict):
        raise GateError(f"{path}: not a JSON object")
    key = data.get("key")
    if not isinstance(key, dict) or any(f not in key for f in KEY_FIELDS):
        raise GateError(f"{path}: key needs {', '.join(KEY_FIELDS)}")
    cases = data.get("cases")
    if isinstance(cases, list):
        if not all(isinstance(c, dict) and "case_id" in c for c in cases):
            raise GateError(f"{path}: every case needs a case_id")
    elif not isinstance(cases, dict):
        raise GateError(f"{path}: cases is missing or not a list or object")
    return data


def per_op(case):
    try:
        name = case["case_id"]
        elapsed = case["elapsed_ns"]
        operations = case["operations"]
    except (KeyError, TypeError):
        raise GateError(f"a case needs case_id, elapsed_ns and operations: {case!r}")
    if not all(
        isinstance(v, (int, float)) and math.isfinite(v) for v in (elapsed, operations)
    ):
        raise GateError(f"{name}: elapsed_ns and operations must be finite numbers")
    if operations <= 0:
        raise GateError(f"{name}: no operations")
    if elapsed < 0:
        raise GateError(f"{name}: negative elapsed time")
    return elapsed / operations


def sample_medians(samples):
    """{case_id: [ns per op in each run]} and the common key."""
    key = None
    runs = {}
    for sample in samples:
        this = {f: sample["key"][f] for f in KEY_FIELDS}
        if key is None:
            key = this
        elif this != key:
            raise GateError("samples come from different configurations")
        for case in sample["cases"]:
            runs.setdefault(case["case_id"], []).append(per_op(case))
    return key, runs


def emit_baseline(samples):
    key, runs = sample_medians(samples)
    return {
        "key": key,
        "cases": {
            case: {
                "median_ns_per_op": budget.median(values),
                "samples_ns_per_op": values,
            }
            for case, values in sorted(runs.items())
        },
    }


def compare(baseline, samples, rel, absolute_ns, floor_ns):
    key, runs = sample_medians(samples)
    want = {f: baseline["key"][f] for f in KEY_FIELDS}
    if key != want:
        raise GateError(f"baseline is for {want}, samples are for {key}")
    failures = []
    for case, values in sorted(runs.items()):
        known = baseline["cases"].get(case)
        if known is None:
            continue
        allowance = budget.minimum_delta(absolute_ns, known.get("samples_ns_per_op"))
        message = budget.gate(
            case,
            known["median_ns_per_op"],
            budget.median(values),
            rel,
            allowance,
            floor_ns,
            unit="ns/op",
        )
        if message:
            failures.append(message)
    for case in sorted(set(baseline["cases"]) - set(runs)):
        failures.append(f"{case}: in the baseline but missing from the samples")
    return failures


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("baseline", type=Path)
    parser.add_argument("samples", type=Path, nargs="+")
    parser.add_argument("--rel", type=float, default=0.25)
    parser.add_argument("--absolute-ns", type=float, default=2000.0)
    parser.add_argument("--floor-ns", type=float, default=500.0)
    parser.add_argument("--emit-baseline", action="store_true")
    args = parser.parse_args(argv)
    try:
        samples = [load(p) for p in args.samples]
        if args.emit_baseline:
            json.dump(emit_baseline(samples), sys.stdout, indent=2)
            print()
            return 0
        failures = compare(
            load(args.baseline), samples, args.rel, args.absolute_ns, args.floor_ns
        )
    except GateError as err:
        print(f"bench-gate: {err}", file=sys.stderr)
        return 2
    for line in failures:
        print(f"REGRESSION {line}")
    if not failures:
        print("bench-gate: within budget")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
