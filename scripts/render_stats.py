"""Budgets on the render-stats TSV that libx11-compat writes.

The file has one "window" row for each window a present handled and one batch
row ("drawWindowDataToScreen") for each pass. The budget caps what the window
rows add up to, so a change that reads more back from the renderer fails even
when it is not slower on the machine that ran it.
"""

import csv
import json
import math
import sys

# What a budget holds, and the total of the window rows each one limits.
CAPS = (
    "successful_presents",
    "max_window_read_calls",
    "max_window_read_bytes",
    "total_read_pixels",
)

REQUIRED_COLUMNS = (
    "event",
    "windows",
    "read_calls",
    "read_pixels",
    "read_bytes",
    "path",
)

# The rows the library writes. Anything else is a malformed file, not a row to
# skip: a misspelled "window" would otherwise drop its reads from the totals.
EVENTS = ("window", "drawWindowDataToScreen")
ACCELERATED_PATHS = ("accelerated", "fallback")
SOFTWARE_PATHS = ("software", "scaled", "overlay")
PATHS = ACCELERATED_PATHS + SOFTWARE_PATHS


def present_path(paths):
    """The path a run's budget is keyed by. A window that fell back first tried
    the accelerated path, so it belongs to an accelerated run: one fallback must
    not move a run to a key that has no budget.
    """
    if set(ACCELERATED_PATHS) & set(paths):
        return "accelerated"
    if set(paths) <= set(SOFTWARE_PATHS):
        return "software"
    return "+".join(sorted(paths))


class BudgetError(Exception):
    pass


def _count(row, column, path):
    try:
        value = int(row[column])
    except (KeyError, TypeError, ValueError):
        raise BudgetError(f"{path}: {column} is not a number in row {row!r}")
    if value < 0:
        raise BudgetError(f"{path}: {column} is negative in row {row!r}")
    return value


def totals(path):
    """The four measures of the window rows of a render-stats file."""
    try:
        f = open(path, newline="")
    except OSError as error:
        raise BudgetError(f"render stats {path}: {error}")
    with f:
        try:
            reader = csv.DictReader(f, delimiter="\t")
            names = reader.fieldnames or []
            missing = [c for c in REQUIRED_COLUMNS if c not in names]
            if missing:
                raise BudgetError(f"{path}: missing column(s) {', '.join(missing)}")
            if len(set(names)) != len(names):
                raise BudgetError(f"{path}: a column name is repeated")
            every = list(reader)
        except (UnicodeDecodeError, csv.Error) as error:
            raise BudgetError(f"{path}: unreadable render stats: {error}")
    for row in every:
        if None in row or None in row.values():
            raise BudgetError(f"{path}: malformed row {row!r}")
        if row["event"] not in EVENTS:
            raise BudgetError(f"{path}: unknown event {row['event']!r}")
    rows = [r for r in every if r["event"] == "window"]
    if not rows:
        raise BudgetError(f"{path}: no window rows")
    paths = sorted({r["path"] for r in rows})
    if "" in paths:
        raise BudgetError(f"{path}: a window row has no path")
    unknown = [p for p in paths if p not in PATHS]
    if unknown:
        raise BudgetError(f"{path}: unknown present path {unknown[0]!r}")
    out = {
        "successful_presents": 0,
        "max_window_read_calls": 0,
        "max_window_read_bytes": 0,
        "total_read_pixels": 0,
    }
    for row in rows:
        out["successful_presents"] += _count(row, "windows", path)
        out["max_window_read_calls"] = max(
            out["max_window_read_calls"], _count(row, "read_calls", path)
        )
        out["max_window_read_bytes"] = max(
            out["max_window_read_bytes"], _count(row, "read_bytes", path)
        )
        out["total_read_pixels"] += _count(row, "read_pixels", path)
    out["paths"] = paths
    out["path"] = present_path(paths)
    return out


def load_budget(path):
    try:
        with open(path) as f:
            doc = json.load(f)
    except (OSError, ValueError) as error:
        raise BudgetError(f"render stats budget {path}: {error}")
    budgets = doc.get("budgets") if isinstance(doc, dict) else None
    if not isinstance(budgets, dict) or not budgets:
        raise BudgetError(f"render stats budget {path}: no budgets")
    for key, entry in budgets.items():
        caps = entry.get("caps") if isinstance(entry, dict) else None
        if not isinstance(caps, dict):
            raise BudgetError(f"render stats budget {path}: {key} has no caps")
        for cap in CAPS:
            value = caps.get(cap)
            if not isinstance(value, int) or isinstance(value, bool) or value < 0:
                raise BudgetError(
                    f"render stats budget {path}: {key}.{cap} is not a count"
                )
    return budgets


def check(measured, budgets, key):
    """Errors of measured against the budget of key; None if key has none."""
    budget = budgets.get(f"{key}-{measured['path']}")
    if budget is None:
        return None
    return [
        f"{cap} {measured[cap]} is over the cap {budget['caps'][cap]}"
        for cap in CAPS
        if measured[cap] > budget["caps"][cap]
    ]


def assert_render_stats(stats_path, budget_path, key):
    """Raise BudgetError if the render stats of a run break their budget.

    A budget is keyed by what it was measured on: KEY-PATH, where KEY names the
    OS and SDL backend and PATH the present path the window rows took. A key
    that has no budget is reported and passes, so a platform that has not been
    measured is not failed by another's numbers.
    """
    measured = totals(stats_path)
    budgets = load_budget(budget_path)
    errors = check(measured, budgets, key)
    name = f"{key}-{measured['path']}"
    if errors is None:
        print(
            f"warning: render stats: no budget for {name} (have "
            f"{', '.join(sorted(budgets))}); not checked",
            file=sys.stderr,
        )
        return measured
    if errors:
        raise BudgetError(f"render stats over budget for {name}: " + "; ".join(errors))
    return measured


def headroom(observed, factor):
    return {cap: math.ceil(observed[cap] * factor) for cap in CAPS}


def record(stats_paths, key, factor=1.25):
    """One budget entry from the runs at stats_paths: the largest of each
    measure, with headroom because the count of presents depends on timing.
    """
    if not (
        isinstance(factor, (int, float))
        and not isinstance(factor, bool)
        and math.isfinite(factor)
        and factor >= 1
    ):
        raise BudgetError(f"headroom {factor!r} is not a number of at least 1")
    runs = [totals(p) for p in stats_paths]
    paths = {r["path"] for r in runs}
    if len(paths) != 1:
        raise BudgetError(f"runs took different present paths: {sorted(paths)}")
    observed = {cap: max(r[cap] for r in runs) for cap in CAPS}
    name = f"{key}-{runs[0]['path']}"
    return name, {
        "runs": len(runs),
        "observed": observed,
        "headroom": factor,
        "caps": headroom(observed, factor),
    }
