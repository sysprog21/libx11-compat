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

KEY = {
    "os": "linux",
    "arch": "x86_64",
    "runner_image": "ubuntu-24.04",
    "sdl_backend": "sdl2",
}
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

        # A press and the map it caused in the same millisecond still pair.
        same_ms = [
            {"t_ms": 40, "kind": "ButtonPress", "window": 1},
            {"t_ms": 40, "kind": "MapNotify", "window": 2},
        ]
        if miner.extract_spans(same_ms, "ButtonPress", "MapNotify", 200) != [0]:
            print("FAIL: a map in the press's own millisecond was dropped")
            return 1

        # A map recorded before the press in the same millisecond is the
        # answer to an earlier input, not to this one.
        map_first = [
            {"t_ms": 40, "kind": "MapNotify", "window": 2},
            {"t_ms": 40, "kind": "ButtonPress", "window": 1},
        ]
        if miner.extract_spans(map_first, "ButtonPress", "MapNotify", 200) != []:
            print("FAIL: a map before the press was taken as its answer")
            return 1
        # A present exactly at the deadline is inside the window.
        edge = [
            {"t_ms": 0, "kind": "ButtonPress", "window": 1},
            {"t_ms": 10, "kind": "Present", "window": 1},
            {"t_ms": 200, "kind": "Present", "window": 1},
        ]
        if miner.extract_present_intervals(edge, 200) != [190]:
            print("FAIL: a present at the deadline was dropped")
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


def check_render_stats_budget():
    import render_stats

    header = (
        "event\telapsed_ms\treadback_ms\tupdate_ms\twindows\tpixels\tread_calls"
        "\tread_pixels\tread_bytes\tupdate_rects\tupdate_bytes\twindow\tpath\n"
    )

    def tsv(rows, head=header):
        return head + "".join(
            f"{e}\t1.0\t0.1\t0.1\t{w}\t{px}\t{c}\t{px}\t{b}\t1\t{b}\t1\tsoftware\n"
            for e, w, px, c, b in rows
        )

    two = [
        ("window", 1, 100, 1, 400),
        ("window", 1, 400, 2, 1600),
        ("drawWindowDataToScreen", 2, 500, 3, 2000),
    ]
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        runs = []
        for i, scale in enumerate((1, 2, 1)):
            rows = [(e, w, px * scale, c, b * scale) for e, w, px, c, b in two]
            path = tmp / f"run{i}.tsv"
            path.write_text(tsv(rows))
            runs.append(path)
        name, entry = render_stats.record(runs, "linux-sdl2", 1.0)
        if name != "linux-sdl2-software" or entry["caps"] != {
            "successful_presents": 2,
            "max_window_read_calls": 2,
            "max_window_read_bytes": 3200,
            "total_read_pixels": 1000,
        }:
            print(f"FAIL: recorded {name} {entry['caps']}")
            return 1
        budget = tmp / "budget.json"
        budget.write_text(json.dumps({"budgets": {name: entry}}))
        render_stats.assert_render_stats(runs[0], budget, "linux-sdl2")  # under
        render_stats.assert_render_stats(runs[1], budget, "linux-sdl2")  # at the caps
        render_stats.assert_render_stats(runs[0], budget, "darwin-sdl2")  # no entry

        def bad(label, stats_text, budget_doc=None, key="linux-sdl2"):
            stats = tmp / "bad.tsv"
            stats.write_text(stats_text)
            limits = tmp / "bad.json"
            limits.write_text(
                budget_doc
                if budget_doc is not None
                else json.dumps({"budgets": {name: entry}})
            )
            try:
                render_stats.assert_render_stats(stats, limits, key)
            except render_stats.BudgetError:
                return 0
            print(f"FAIL: render stats budget accepted {label}")
            return 1

        over = lambda **kw: tsv(
            [
                (
                    "window",
                    kw.get("w", 1),
                    kw.get("px", 100),
                    kw.get("c", 1),
                    kw.get("b", 400),
                )
            ]
        )
        failures = (
            bad("more presents", tsv([("window", 1, 1, 1, 4)] * 3)),
            bad("more read calls", over(c=3)),
            bad("more read bytes", over(b=3201)),
            bad("more read pixels", tsv([("window", 1, 600, 1, 400)] * 2)),
            bad("no window rows", tsv([("drawWindowDataToScreen", 1, 1, 1, 4)])),
            bad("a missing column", "event\twindows\nwindow\t1\n"),
            bad("a negative count", over(c=-1)),
            bad(
                "a count that is not a number", over().replace("\t400\t", "\tmany\t", 1)
            ),
            bad("a malformed budget", over(), "not json"),
            bad("no path column", over().replace("\tpath", "\tpth", 1)),
            bad("a blank path", over().replace("software", "")),
            bad(
                "a repeated column that hides a count",
                over().replace("\tupdate_rects", "\tread_calls", 1),
            ),
            bad("a misspelled path", over().replace("software", "softwrae")),
            bad("a short row", over().replace("\tsoftware", "")),
            bad("an unknown event", over().replace("window\t1.0", "window \t1.0", 1)),
            bad("an empty budget", over(), json.dumps({"budgets": {}})),
            bad(
                "a cap that is missing",
                over(),
                json.dumps({"budgets": {name: {"caps": {"successful_presents": 1}}}}),
            ),
        )
        if any(failures):
            return 1
        for factor in (0.5, -1, float("nan"), float("inf")):
            try:
                render_stats.record(runs, "linux-sdl2", factor)
            except render_stats.BudgetError:
                continue
            print(f"FAIL: a headroom of {factor} was accepted")
            return 1

        # A window that fell back tried the accelerated path first, so the run
        # is keyed as an accelerated one and not moved to a key of its own.
        if (
            render_stats.present_path(["overlay", "software"]) != "software"
            or (render_stats.present_path(["fallback", "software"]) != "accelerated")
            or (render_stats.present_path(["scaled", "software"]) != "software")
        ):
            print("FAIL: present paths were keyed wrongly")
            return 1
        try:
            render_stats.assert_render_stats(tmp / "absent.tsv", budget, "linux-sdl2")
        except render_stats.BudgetError:
            return 0
        print("FAIL: a missing render stats file was accepted")
        return 1


def check_texture_byte_rule():
    spec = importlib.util.spec_from_file_location(
        "run_ui_replay_tex", ROOT / "scripts" / "run-ui-replay.py"
    )
    replay = importlib.util.module_from_spec(spec)
    sys.modules["run_ui_replay_tex"] = replay
    spec.loader.exec_module(replay)
    counters = {"texture_bytes": 100, "texture_bytes_peak": 5000}
    if replay.check_texture_bytes(counters, 5000) != 5000:  # at the ceiling
        print("FAIL: the peak at the ceiling was not returned")
        return 1
    for label, fixture, limit in (
        ("above the ceiling", counters, 4999),
        (
            "a level over the ceiling the peak has not caught up to",
            {"texture_bytes": 6000, "texture_bytes_peak": 5000},
            5500,
        ),
        ("no counters", None, 10**12),
        ("no texture counter", {"read_calls": 1}, 10**12),
    ):
        try:
            replay.check_texture_bytes(fixture, limit)
        except replay.ReplayError:
            continue
        print(f"FAIL: assert-texture-bytes accepted {label}")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        raw = Path(tmp) / "c.bin"
        names = ["read_calls", "texture_bytes", "texture_bytes_peak"]
        raw.with_name("c.bin.names").write_text("\n".join(names) + "\n")
        raw.write_bytes(b"".join(v.to_bytes(8, sys.byteorder) for v in (3, 7, 9)))
        if replay.read_render_counters(raw) != {
            "read_calls": 3,
            "texture_bytes": 7,
            "texture_bytes_peak": 9,
        }:
            print("FAIL: the counter file was misread")
            return 1
    return 0


def main():
    if check_texture_byte_rule() or check_render_stats_budget():
        return 1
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
        mismatched = [
            write(tmp, f"m{i}.json", sample(rng, key=other)) for i in range(5)
        ]
        if gate.main([baseline, *mismatched]) != 2:
            print("FAIL: a different configuration was compared")
            return 1

        # A sample that is valid JSON but not an object is unusable input (2),
        # not a measured regression (1).
        bare = [write(tmp, f"b{i}.json", []) for i in range(2)]
        if gate.main([baseline, *bare]) != 2:
            print("FAIL: a sample that is not an object was not rejected as input")
            return 1

        # Malformed nested data is unusable input (2), not a crash or a pass.
        nan_sample = write(
            tmp,
            "nan.json",
            {
                "key": KEY,
                "cases": [
                    {"case_id": "c", "elapsed_ns": float("nan"), "operations": 1}
                ],
            },
        )
        bad_cases = write(tmp, "badcases.json", {"key": KEY, "cases": "oops"})
        for label, path in (
            ("a NaN time", nan_sample),
            ("cases of the wrong type", bad_cases),
        ):
            if gate.main([baseline, path]) != 2:
                print(f"FAIL: {label} was not rejected as unusable input")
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
        tiny = {
            "key": KEY,
            "cases": {
                "quick": {
                    "median_ns_per_op": 10.0,
                    "samples_ns_per_op": [10.0, 10.0, 10.0],
                }
            },
        }
        quick = write(
            tmp,
            "quick.json",
            {
                "key": KEY,
                "cases": [{"case_id": "quick", "elapsed_ns": 400, "operations": 1}],
            },
        )
        if gate.main([write(tmp, "tiny.json", tiny), quick]) != 0:
            print("FAIL: a case under the floor was failed")
            return 1
    print("test-bench-gate: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
