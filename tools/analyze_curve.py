#!/usr/bin/env python3
"""Load curves of the transit nodes from runs with the pass timing.

    python3 tools/analyze_curve.py DIR[=LABEL] [DIR[=LABEL] ...]
                                   [--all] [--csv FILE] [--plot FILE]

DIR is a measurement directory of tools/longrun.py --cycles passes,
usually with --curve (fine level plan, common/workload.h); LABEL names
it (default: the directory name). Per routing and offered load:

* carried load: responses per second at the sink (slots.csv) and what
  the source sent
* per transit node and slot, as a share of the clock in the send
  window (all traffic of a slot falls into it, as in
  tools/analyze_cycles.py): the work (fetching, injecting, the injector full, the true
  cost of the interrupts -- tools/analyze_passes.py) and, apart from
  it, the waiting for the due time of a response (idle time of the
  workload, see DOCUMENTATION.md 10.10)
* transport interrupts per second of the send window (PIO0_IRQ_0 +
  PIO1_IRQ_0)
* work per request received

Per node the median over the slots of a level, then the mean over the
14 transit nodes; "busiest" is the node with the largest work share.
Only error-free slots count.

--csv writes every level as one line per run and routing, --plot a
PNG with the curves (needs matplotlib). Without --all the tables show
the levels in 10000/s steps and max.
"""

import argparse
import collections
import csv
import statistics
import sys
from pathlib import Path

from analyze_cycles import TRANSPORT_IRQS, fmt, level_order
from analyze_passes import load as load_passes
from analyze_passes import mean_cost, split
from cubelog import SLOT_SEND_MS

WINDOW_S = SLOT_SEND_MS / 1000
ROUTES = ("balanced", "e-cube")
# Categorical slots 1-3 of the reference palette, in fixed order.
COLORS = ("#2a78d6", "#eb6834", "#1baf7a")


def load_slots(path):
    """Read the carried load per level from slots.csv.

    Args:
        path: Measurement directory.

    Returns:
        Dict (route, offered) -> (median responses/s, median sent/s,
        number of error-free slots).
    """
    resp = collections.defaultdict(list)
    sent = collections.defaultdict(list)
    with open(Path(path) / "slots.csv", newline="") as fh:
        for r in csv.DictReader(fh):
            if r["status"] != "ok" or not r["offered"]:
                continue
            key = (r["route"], int(r["offered"]))
            resp[key].append(float(r["responses_s"]))
            sent[key].append(int(r["sent"]) / WINDOW_S)
    return {k: (statistics.median(v), statistics.median(sent[k]), len(v))
            for k, v in resp.items()}


def slot_figures(r, idle):
    """Figures of one node in one slot.

    Args:
        r: Parsed row (analyze_passes.parse_pass_row()).
        idle: Cycles of an idle pass at this node and level.

    Returns:
        Dict of shares, rates and cycles per request.
    """
    sp = split(r, idle)
    work = sp["fetch"] + sp["inject"] + sp["full"] + sp["irq"]
    req = r["requests"]
    tirq = sum(r["irqs"].get(i, (0, 0, 0))[0] for i in TRANSPORT_IRQS)
    window = r["total"] * 1e6 / r["us"] * WINDOW_S   # clock in the window
    return {
        "work_share": work / window,
        "waiting_share": sp["waiting"] / window,
        "irq_share": sp["irq"] / window,
        "tirq_s": tirq / WINDOW_S,
        "req_s": req / WINDOW_S,
        "passes_s": r["passes"] * 1e6 / r["us"],
        "work_req": work / req if req else None,
        "fetch_req": sp["fetch"] / req if req else None,
        "inject_req": (sp["inject"] + sp["full"]) / req if req else None,
        "irq_req": sp["irq"] / req if req else None,
        "waiting_req": sp["waiting"] / req if req else None,
    }


def node_medians(rows):
    """Median over the slots of one node at one level.

    Args:
        rows: Parsed rows of the node at the level.

    Returns:
        Dict name -> median (None where no slot gives a value).
    """
    idle = mean_cost(rows, 0)
    figs = [slot_figures(r, idle) for r in rows]
    out = {}
    for name in figs[0]:
        v = [f[name] for f in figs if f[name] is not None]
        out[name] = statistics.median(v) if v else None
    return out


def mean_of(nodes, name):
    """Mean of one figure over the nodes that give a value.

    Args:
        nodes: Dict address -> node medians.
        name: Figure.

    Returns:
        The mean, or None.
    """
    v = [n[name] for n in nodes.values() if n[name] is not None]
    return sum(v) / len(v) if v else None


def level_line(label, key, boards, slots):
    """All figures of one run at one level.

    Args:
        label: Name of the run.
        key: (route, offered).
        boards: Dict address -> parsed rows.
        slots: Result of load_slots() for this run.

    Returns:
        Dict for the tables, the CSV and the plot.
    """
    nodes = {a: node_medians(rows) for a, rows in boards.items() if rows}
    busiest = max(nodes, key=lambda a: nodes[a]["work_share"])
    carried, sent, n_ok = slots.get(key, (None, None, 0))
    line = {"run": label, "route": key[0], "offered": key[1],
            "slots": n_ok, "carried_s": carried, "sent_s": sent,
            "busiest": busiest,
            "work_share_max": nodes[busiest]["work_share"],
            "tirq_s_max": max(n["tirq_s"] for n in nodes.values())}
    for name in ("req_s", "passes_s", "work_share", "waiting_share",
                 "irq_share", "tirq_s", "work_req", "fetch_req",
                 "inject_req", "irq_req", "waiting_req"):
        line[name] = mean_of(nodes, name)
    return line


def shown(offered, every_level):
    """Whether a level appears in the tables.

    Args:
        offered: Offered load, 0 = max.
        every_level: True with --all.

    Returns:
        True if the level is shown.
    """
    return every_level or offered == 0 or offered % 10000 == 0


def pct(v):
    """Format a share as percent.

    Args:
        v: Share 0..1 or None.

    Returns:
        String like '3.41 %'.
    """
    return "--" if v is None else f"{100 * v:.2f} %"


def print_tables(lines, every_level):
    """Print one markdown table per routing.

    Args:
        lines: Level lines of all runs.
        every_level: Show all levels instead of a selection.
    """
    for route in ROUTES:
        sel = [x for x in lines if x["route"] == route
               and shown(x["offered"], every_level)]
        if not sel:
            continue
        print(f"## {route}\n")
        print("| offered/s | run | slots | responses/s | work, mean | work, "
              "busiest | waiting, mean | transport IRQs/s, mean (max) "
              "| work per request |")
        print("|---|---|---:|---:|---:|---:|---:|---:|---:|")
        for x in sorted(sel, key=lambda x: (level_order((route, x["offered"])),
                                            x["run"])):
            print(f"| {x['offered'] or 'max'} | {x['run']} | {x['slots']} "
                  f"| {fmt(x['carried_s'])} | {pct(x['work_share'])} "
                  f"| {pct(x['work_share_max'])} ({x['busiest']}) "
                  f"| {pct(x['waiting_share'])} "
                  f"| {fmt(x['tirq_s'])} ({fmt(x['tirq_s_max'])}) "
                  f"| {fmt(x['work_req'])} |")
        print()


def write_csv(lines, path):
    """Write all level lines as CSV.

    Args:
        lines: Level lines of all runs.
        path: Output file.
    """
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(lines[0]))
        w.writeheader()
        w.writerows(lines)


def plot(lines, runs, path):
    """Draw the curves: one column per routing, one row per measure.

    Args:
        lines: Level lines of all runs.
        runs: Labels in their order (fixes the colours).
        path: PNG file.
    """
    try:
        import matplotlib
    except ImportError:
        sys.exit("--plot needs matplotlib (e.g. apt install python3-matplotlib)")
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    rows = (("carried_s", "responses/s", "offered requests/s", 1e-3),
            ("work_share", "work, mean of the nodes [%]", None, 100),
            ("work_share_max", "work, busiest node [%]", None, 100),
            ("tirq_s", "transport IRQs/s, mean", None, 1e-3))
    fig, axes = plt.subplots(len(rows), len(ROUTES), figsize=(11, 12),
                             sharex="row", squeeze=False)
    for col, route in enumerate(ROUTES):
        for row, (name, ylabel, xlabel, scale) in enumerate(rows):
            ax = axes[row][col]
            for i, label in enumerate(runs):
                # max has no offered rate: only where x is the carried load
                sel = sorted((x for x in lines if x["run"] == label
                              and x["route"] == route
                              and (x["offered"] or not xlabel)
                              and x[name] is not None
                              and x["carried_s"] is not None),
                             key=lambda x: x["carried_s"])
                if not sel:
                    continue
                xs = [(x["offered"] if xlabel else x["carried_s"]) / 1e3
                      for x in sel]
                ys = [x[name] * scale for x in sel]
                ax.plot(xs, ys, color=COLORS[i % len(COLORS)], lw=2,
                        label=label)
            ax.set_xlabel((xlabel or "carried responses/s")
                          + " [thousands]", color="#52514e")
            ax.set_ylabel(ylabel + (" [thousands]" if scale == 1e-3
                                    and name != "carried_s" else ""),
                          color="#52514e")
            if name == "carried_s":
                ax.set_ylabel("carried responses/s [thousands]",
                              color="#52514e")
            ax.grid(True, color="#e6e5e1", lw=0.8)
            for s in ("top", "right"):
                ax.spines[s].set_visible(False)
            ax.set_ylim(bottom=0)
            ax.set_xlim(left=0)
        axes[0][col].set_title(route, color="#0b0b0b")
    axes[0][0].legend(frameon=False)
    fig.tight_layout()
    fig.savefig(path, dpi=120, facecolor="#fcfcfb")


def main():
    """Print the tables and write the optional CSV and plot."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("dirs", nargs="+", metavar="DIR[=LABEL]")
    ap.add_argument("--all", action="store_true",
                    help="all levels in the tables")
    ap.add_argument("--csv", metavar="FILE", help="all levels as CSV")
    ap.add_argument("--plot", metavar="FILE", help="curves as PNG")
    args = ap.parse_args()

    lines, runs = [], []
    for d in args.dirs:
        path, _, label = d.partition("=")
        label = label or Path(path).name
        runs.append(label)
        data = load_passes(path)
        slots = load_slots(path)
        for key in sorted(data, key=level_order):
            lines.append(level_line(label, key, data[key], slots))
    if not lines:
        sys.exit("no levels found")

    print_tables(lines, args.all)
    if args.csv:
        write_csv(lines, args.csv)
    if args.plot:
        plot(lines, runs, args.plot)


if __name__ == "__main__":
    main()
