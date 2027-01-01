#!/usr/bin/env python3
"""bench-gate accepts noise, reports a step, and rejects mismatched keys."""

import importlib.util
import json
import random
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# python -I drops the script directory, and the gate scripts import their helper.
sys.path.insert(0, str(ROOT / "scripts"))
spec = importlib.util.spec_from_file_location(
    "bench_gate", ROOT / "scripts" / "bench-gate.py"
)
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)

KEY = {"os": "linux", "arch": "x86_64", "runner_image": "ubuntu-24.04", "sdl_backend": "sdl2"}
CASES = {"fill": 10_000.0, "copy": 50_000.0}


def sample(rng, scale=1.0, key=None, jitter=0.03):
    cases = []
    for case_id, ns in CASES.items():
        ops = 1000
        ns_per_op = ns * scale * (1 + rng.uniform(-jitter, jitter))
        cases.append(
            {"case_id": case_id, "elapsed_ns": int(ns_per_op * ops), "operations": ops}
        )
    return {"key": key or KEY, "cases": cases}


def write(directory, name, data):
    path = directory / name
    path.write_text(json.dumps(data))
    return str(path)


def check_present_intervals():
    spec = importlib.util.spec_from_file_location(
        "mine_timeline", ROOT / "scripts" / "mine-timeline-latency.py"
    )
    miner = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(miner)

    def rec(t, kind, window=0):
        return {"t_ms": t, "kind": kind, "window": window}

    records = [
        rec(0, "ButtonPress"),
        rec(10, "Present", 1),
        rec(20, "Present", 2),
        rec(30, "Present", 1),
        rec(70, "Present", 1),  # 20 and 40 for window 1
        rec(90, "Present", 2),  # 70 for window 2
        rec(100, "KeyPress"),  # closes the first sample window
        rec(120, "Present", 1),  # first of the new window: no pair across inputs
        rec(150, "Present", 1),  # 30
        rec(400, "Present", 1),  # past the 200 ms deadline: not counted
    ]
    gaps = miner.extract_present_intervals(records, 200)
    if sorted(gaps) != [20, 30, 40, 70]:
        print(f"FAIL: present intervals were {sorted(gaps)}")
        return 1
    p95 = miner.percentile(gaps, 95)
    if abs(p95 - 65.5) > 1e-9:
        print(f"FAIL: present p95 was {p95}")
        return 1
    if miner.extract_present_intervals([rec(5, "Present", 1)], 200) != []:
        print("FAIL: presents with no input made intervals")
        return 1
    if miner.percentile([], 95) is not None:
        print("FAIL: an empty p95 is not null")
        return 1
    return 0


def check_required_spans_and_advisory():
    """A missing required span and a slow span fail strictly, and only report in
    advisory mode."""
    spec = importlib.util.spec_from_file_location(
        "mine_timeline_spans", ROOT / "scripts" / "mine-timeline-latency.py"
    )
    miner = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(miner)
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        timeline = tmp / "timeline.jsonl"
        # A press answered by a map 200 ms later: 10x the 20 ms baseline.
        timeline.write_text(
            '{"t_ms":0,"kind":"ButtonPress","window":1}\n'
            '{"t_ms":200,"kind":"MapNotify","window":2}\n'
        )
        baseline = tmp / "baseline.json"
        baseline.write_text(json.dumps({"menu_open_ms": {"median_ms": 20}}))
        out = tmp / "out.json"
        base = [str(timeline), "--out", str(out), "--baseline", str(baseline)]

        for label, extra, want in (
            ("slowdown", [], 1),
            ("slowdown, advisory", ["--advisory"], 0),
            ("missing span", ["--require-span", "keyboard_settle_ms"], 1),
            (
                "missing span, advisory",
                ["--require-span", "keyboard_settle_ms", "--advisory"],
                1,
            ),
        ):
            if miner.main(base + extra) != want:
                print(f"FAIL: {label} did not exit {want}")
                return 1

        # Presents recorded out of order still pair by time, never negative.
        out_of_order = [
            {"t_ms": 0, "kind": "ButtonPress", "window": 1},
            {"t_ms": 30, "kind": "Present", "window": 1},
            {"t_ms": 10, "kind": "Present", "window": 1},
        ]
        if miner.extract_present_intervals(out_of_order, 200) != [20]:
            print("FAIL: out-of-order presents paired wrongly")
            return 1

        # Within budget, and every required span present: strict passes.
        baseline.write_text(json.dumps({"menu_open_ms": {"median_ms": 190}}))
        if miner.main(base + ["--require-span", "menu_open_ms"]) != 0:
            print("FAIL: a comparable run with its span was rejected")
            return 1
    return 0


def check_percentile_agrees_with_median():
    import perf_budget

    for values in ([4], [3, 1], [5, 1, 9], [2, 8, 4, 6], [1.5, 0.5, 10.0, 2.0, 7.5]):
        if abs(perf_budget.percentile(values, 50) - perf_budget.median(values)) > 1e-9:
            print(f"FAIL: percentile 50 and median differ for {values}")
            return 1
    return 0


def check_rss_rules():
    spec = importlib.util.spec_from_file_location(
        "run_ui_replay", ROOT / "scripts" / "run-ui-replay.py"
    )
    replay = importlib.util.module_from_spec(spec)
    sys.modules["run_ui_replay"] = replay
    spec.loader.exec_module(replay)

    sampler = replay.RssSampler(reader=lambda pid, it=iter([100, 300, 200]): next(it))
    for _ in range(3):
        sampler.sample(1)
    if sampler.peak_bytes != 300:
        print(f"FAIL: peak RSS was {sampler.peak_bytes}")
        return 1
    replay.check_rss_limit(sampler, 300)  # at the limit is within it
    for label, fixture, limit in (
        ("over limit", sampler, 299),
        ("no sample", replay.RssSampler(reader=lambda pid: None), 10**12),
        ("sampling off", None, 10**12),
    ):
        try:
            replay.check_rss_limit(fixture, limit)
        except replay.ReplayError:
            continue
        print(f"FAIL: assert-rss accepted {label}")
        return 1
    return 0


def main():
    if check_percentile_agrees_with_median() or check_rss_rules():
        return 1
    if check_present_intervals() or check_required_spans_and_advisory():
        return 1
    rng = random.Random(7)
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        base = gate.emit_baseline([sample(rng) for _ in range(5)])
        baseline = write(tmp, "baseline.json", base)

        noisy = [write(tmp, f"n{i}.json", sample(rng, jitter=0.08)) for i in range(5)]
        if gate.main([baseline, *noisy]) != 0:
            print("FAIL: a noisy comparable run was rejected")
            return 1

        step = [write(tmp, f"s{i}.json", sample(rng, scale=2.0)) for i in range(5)]
        if gate.main([baseline, *step]) != 1:
            print("FAIL: a 2x step was not reported")
            return 1

        # A benchmark that stopped producing rows must not pass unnoticed.
        missing = []
        for i in range(5):
            data = sample(rng)
            data["cases"] = [c for c in data["cases"] if c["case_id"] != "copy"]
            missing.append(write(tmp, f"x{i}.json", data))
        if gate.main([baseline, *missing]) != 1:
            print("FAIL: a baseline case missing from the samples passed")
            return 1

        other = dict(KEY, runner_image="macos-14")
        mismatched = [write(tmp, f"m{i}.json", sample(rng, key=other)) for i in range(5)]
        if gate.main([baseline, *mismatched]) != 2:
            print("FAIL: a different configuration was compared")
            return 1

        # Startup rows have one operation each and a few big phases; a seeded
        # slowdown of the cold font lookup is caught and the others are not.
        startup = {
            "startup-XOpenDisplay": 50_000_000.0,
            "startup-first-XLoadQueryFont": 91_000_000.0,
            "startup-repeat-XLoadQueryFont": 180_000.0,
            "startup-first-XCreateWindow": 7_000.0,
        }

        def startup_sample(slow=1.0):
            rows = []
            for case_id, ns in startup.items():
                scale = slow if case_id == "startup-first-XLoadQueryFont" else 1.0
                rows.append(
                    {
                        "case_id": case_id,
                        "elapsed_ns": int(ns * scale * (1 + rng.uniform(-0.04, 0.04))),
                        "operations": 1,
                    }
                )
            return {"key": KEY, "cases": rows}

        cold = write(
            tmp,
            "cold.json",
            gate.emit_baseline([startup_sample() for _ in range(5)]),
        )
        same = [write(tmp, f"c{i}.json", startup_sample()) for i in range(5)]
        if gate.main([cold, *same]) != 0:
            print("FAIL: comparable startup runs were rejected")
            return 1
        slow = [write(tmp, f"w{i}.json", startup_sample(slow=1.6)) for i in range(5)]
        if gate.main([cold, *slow]) != 1:
            print("FAIL: a seeded cold-start slowdown was not reported")
            return 1

        # The floor keeps a case too quick to measure from failing.
        tiny = {"key": KEY, "cases": {"quick": {"median_ns_per_op": 10.0,
                                                "samples_ns_per_op": [10.0, 10.0, 10.0]}}}
        quick = write(tmp, "quick.json", {"key": KEY, "cases": [
            {"case_id": "quick", "elapsed_ns": 400, "operations": 1}]})
        if gate.main([write(tmp, "tiny.json", tiny), quick]) != 0:
            print("FAIL: a case under the floor was failed")
            return 1
    print("test-bench-gate: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
