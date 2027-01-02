#!/usr/bin/env python3
"""Record a render-stats budget from the TSVs of several runs of one scenario.

    record-render-budget.py --key linux-sdl2 --out BUDGET.json RUN1.tsv RUN2.tsv ...

The entry is named KEY plus the present path of the runs ("linux-sdl2-software")
and replaces one of that name already in BUDGET.json; other entries stay.
"""

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import render_stats  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument(
        "--key", required=True, help="OS and SDL backend, e.g. linux-sdl2"
    )
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--headroom", type=float, default=1.25)
    parser.add_argument("runs", nargs="+", type=Path)
    args = parser.parse_args()
    try:
        name, entry = render_stats.record(args.runs, args.key, args.headroom)
    except render_stats.BudgetError as error:
        print(error, file=sys.stderr)
        return 1
    doc = {"budgets": {}}
    if args.out.exists():
        doc = json.loads(args.out.read_text())
    doc.setdefault("budgets", {})[name] = entry
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(doc, indent=2, sort_keys=True) + "\n")
    print(f"recorded {name} from {entry['runs']} runs: {entry['caps']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
