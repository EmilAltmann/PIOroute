#!/usr/bin/env python3
"""Error rate per target and route from one or more long runs.

    python3 tools/analyze_edges.py <directory> [<directory> ...]

For every target: how many requests went there, how many were lost on
the way, in how many events (slots), and over which route the requests
ran -- separated by routing. This shows whether the errors are tied to
an edge (then they move with the route) or to the target node (then
they stay with the target).

Only slots that longrun.py analyzed completely are counted (slots.csv);
slots cut off by a reset drop out.
"""

import collections
import csv
import importlib.util
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import ROOT, addr, fields, log_lines, version_text  # noqa: E402

T = list(range(1, 15))

spec = importlib.util.spec_from_file_location(
    "workload", ROOT / "tools" / "analyze_workload.py")
workload = importlib.util.module_from_spec(spec)
spec.loader.exec_module(workload)

# slots.csv of the German longrun: column names and status values.
OLD_COLUMNS = {"epoche": "epoch", "durchlauf": "pass"}
OLD_STATUS = {"fehler": "error", "unvollstaendig": "incomplete"}


def route_str(route, x):
    """Route of a request 0000 -> x as text.

    Args:
        route: 'e-cube' or 'balanced'.
        x: Target node.

    Returns:
        e.g. '0000>0100>1100'.
    """
    rq, _ = workload.routes(route)
    return ">".join(addr(n) for n in workload.path(0, rq[x]))


def read_run(directory):
    """Analyzed slots, source reports and node reports of the faulty slots.

    Only slots that longrun.py analyzed completely are counted
    (slots.csv).

    Args:
        directory: Measurement directory of a long run.

    Returns:
        Tuple (slots, tx, kn): status per slot, WLTX per slot and WLNODE
        per faulty slot and node.
    """
    directory = Path(directory)
    slots = {}
    for r in csv.DictReader(open(directory / "slots.csv")):
        r = {OLD_COLUMNS.get(k, k): v for k, v in r.items()}
        status = OLD_STATUS.get(r["status"], r["status"])
        if status in ("ok", "error"):
            slots[(r["epoch"], r["pass"], r["slot"])] = status

    tx, kn = {}, collections.defaultdict(dict)
    for _, epoch, line in log_lines(directory, ("WLTX ", "WLNODE ")):
        f = fields(line)
        try:
            key = (str(epoch), f["pass"], f["slot"])
        except KeyError:
            continue
        if key not in slots:
            continue
        if line.startswith("WLTX "):
            tx[key] = f
        elif slots[key] == "error":
            kn[key][f.get("node")] = f
    return slots, tx, kn


def main():
    """Print the error rate per target and route for all given directories.

    Returns:
        0, or 1 without a directory.
    """
    if len(sys.argv) < 2:
        print(__doc__)
        return 1

    for directory in sys.argv[1:]:
        slots, tx, kn = read_run(directory)
        requests = collections.defaultdict(lambda: [0] * 14)
        lost = collections.defaultdict(lambda: [0] * 14)
        events = collections.defaultdict(lambda: [0] * 14)
        n_slots = collections.Counter()

        for key, f in tx.items():
            route = f["route"]
            n_slots[route] += 1
            q = [int(v) for v in f["targets"].split(",")]
            for i in range(14):
                requests[route][i] += q[i]
            if slots[key] != "error":
                continue
            for i, x in enumerate(T):
                n = kn[key].get(addr(x))
                if n is None:
                    continue
                d = q[i] - int(n["requests"])
                if d > 0:
                    lost[route][i] += d
                    events[route][i] += 1

        faulty = sum(1 for s in slots.values() if s == "error")
        print()
        print("=" * 78)
        print(f"{directory}")
        print(f"{len(slots)} slots analyzed, {faulty} faulty")
        print("\n".join(version_text(directory)))
        print("=" * 78)
        for route in sorted(requests):
            print(f"\nRouting {route}: {n_slots[route]} slots")
            print(f"  {'target':<7}{'route of the request':<28}{'requests':>13}"
                  f"{'events':>9}{'lost':>10}{'per pkt':>11}")
            for i, x in enumerate(T):
                a = requests[route][i]
                if not a:
                    continue
                v = lost[route][i]
                rate = f"{v / a:.1e}" if v else "-"
                bound = "" if v else f"  (<{3 / a:.0e})"
                print(f"  {addr(x):<7}{route_str(route, x):<28}{a:>13,}"
                      f"{events[route][i]:>9}{v:>10}{rate:>11}{bound}")
        print("\n  per pkt = lost requests / requests. Without loss the 95 % upper")
        print("  bound by the rule of three (3 / requests) is given in brackets.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
