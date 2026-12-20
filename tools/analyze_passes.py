#!/usr/bin/env python3
"""Evaluate the cycle accounting per pass of the main loop (cycles.csv).

    python3 tools/analyze_passes.py DIR[=LABEL] [DIR[=LABEL] ...] [--all]

DIR is a measurement directory of tools/longrun.py --cycles passes
(CUBE_CYCLES_PASS): every transit node times each pass of its main
loop as a whole and books it by kind (transit/mode_workload.c,
pass_kind()):

    words fetched in the pass: 0, 1, 2 or more
    x the oldest response:     queue empty, waiting (not due), due but
                               the injector full, injected

plus the passes at the slot boundary and, as before, every interrupt
(common/cycles.h). A timed pass contains the offset rd of the
measurement; interrupts inside it are taken out and are in the steal.

Budget of a slot: clock x accounted stretch = passes + boundary +
steal + gap. The gap is what lies between two timed passes (the jump
back and half of the measurement); divided by the number of passes it
has to be a small constant -- then every cycle of core 0 is accounted
for.

Per request: what all passes cost beyond an idle pass of the same node
(no word, queue empty), plus the interrupts, divided by the requests --
the full cost of the workload and the transport on core 0. The steal
contains the shim's own ~107 cycles per interrupt (rts - rt), which the
firmware without accounting does not have; the interrupts are
therefore counted at their true cost, n * rt + handler - n * ge, as in
analyze_cycles.py. Only the gap uses the steal as it was. Split into:
fetch (passes with words), inject, injector full, waiting (passes
that only find a response not yet due) and interrupts.

Only error-free slots count. Per level the median over the slots of a
node, then the mean over the 14 nodes. Without --all only a few
levels are shown.
"""

import argparse
import collections
import csv
import statistics
import sys
from pathlib import Path

from analyze_cycles import fmt, level_name, level_order, pair, parse_row

KINDS = 12
STATES = 4
WORDS = ("0 words", "1 word", "2+ words")
INJECT = ("empty", "waiting", "due, full", "injected")
SHOWN = {("balanced", 20000), ("balanced", 80000), ("balanced", 140000),
         ("balanced", 0), ("e-cube", 80000), ("e-cube", 0)}


def kind_name(k):
    """Readable name of a pass kind.

    Args:
        k: 0..11, see pass_kind() in transit/mode_workload.c.

    Returns:
        E.g. '1 word / injected'.
    """
    return f"{WORDS[k // STATES]} / {INJECT[k % STATES]}"


def signed32(c):
    """Read a 32-bit cycle sum of the firmware as signed.

    Interrupts are taken out of a pass by what the shim measured for
    them; for a rare kind with one or two passes in a slot that can come
    out a few cycles below zero, which the uint32 sum on the board wraps.
    A slot has far fewer than 2**31 cycles, so the top bit means negative.

    Args:
        c: Sum as printed (0 .. 2**32 - 1).

    Returns:
        The sum as a signed integer.
    """
    return c - (1 << 32) if c >= (1 << 31) else c


def parse_pass_row(r):
    """Parse one line of cycles.csv of a --cycles passes run.

    Args:
        r: Dict of the csv line.

    Returns:
        Dict with the corrected figures, or None if the line has no
        pass fields.
    """
    base = parse_row(r)
    if base is None or not r.get("cyc_pass"):
        return None
    rd = base["cal"]["rd"]
    kinds = [(n, signed32(c))
             for n, c in (pair(x) for x in r["cyc_pass"].split(";"))]
    if len(kinds) != KINDS:
        return None
    bnd_n, bnd_c = pair(r["cyc_bnd"])
    requests = int(r["requests"] or 0)
    responses = int(r["responses"] or 0)
    passes = sum(n for n, _ in kinds)
    measured = sum(c for _, c in kinds) + bnd_c
    total = base["clk"] * base["us"] / 1e6
    return {
        "us": base["us"], "rd": rd,
        "kinds": [(n, c - n * rd) for n, c in kinds],   # true cycles
        "words2": int(r["cyc_pass_w"]),
        "bnd": (bnd_n, bnd_c - bnd_n * rd),
        "steal": base["steal"],
        "irq": sum(v[1] for v in base["irqs"].values()),
        "irq_n": sum(v[0] for v in base["irqs"].values()),
        "irqs": base["irqs"],
        "requests": requests, "responses": responses,
        "passes": passes,
        # between two timed passes, per pass (includes rd of each pass)
        "gap": (total - measured - base["steal"]) / passes if passes else None,
        "total": total,
    }


def load(path):
    """Read cycles.csv of one measurement directory.

    Args:
        path: Directory.

    Returns:
        Dict (route, offered) -> board -> [parsed rows], error-free
        slots only.
    """
    out = collections.defaultdict(lambda: collections.defaultdict(list))
    f = Path(path) / "cycles.csv"
    if not f.exists():
        sys.exit(f"{f}: missing (run tools/longrun.py with --cycles passes)")
    with open(f, newline="") as fh:
        for r in csv.DictReader(fh):
            if r["status"] != "ok":
                continue
            p = parse_pass_row(r)
            if p is not None:
                out[(r["route"], int(r["offered"]))][r["board"]].append(p)
    if not out:
        sys.exit(f"{f}: no pass fields (run with --cycles passes)")
    return out


def mean_cost(rows, k):
    """Mean cycles of one pass kind over all slots of a node.

    Pooled (sum of cycles / sum of passes), so that rare kinds still get
    a value.

    Args:
        rows: Parsed rows of one node and level.
        k: Pass kind.

    Returns:
        Cycles per pass, or None if the kind never occurred.
    """
    n = sum(r["kinds"][k][0] for r in rows)
    c = sum(r["kinds"][k][1] for r in rows)
    return c / n if n else None


def beyond_idle(r, idle):
    """Cycles of a slot beyond what idle passes would have cost.

    Args:
        r: Parsed row.
        idle: Cycles of an idle pass (kind 0) at this node.

    Returns:
        Sum over the kinds 1..11 of n * (cycles - idle), plus the true
        cost of the interrupts.
    """
    extra = sum(c - n * idle for n, c in r["kinds"][1:])
    return extra + r["irq"]


def split(r, idle):
    """Cycles of a slot beyond idle, by what the passes did.

    Args:
        r: Parsed row.
        idle: Cycles of an idle pass (kind 0) at this node.

    Returns:
        Dict fetch / inject / full / waiting / irq -> cycles.
    """
    return {"fetch": over(r, idle, range(STATES, KINDS)),
            "inject": over(r, idle, [3]), "full": over(r, idle, [2]),
            "waiting": over(r, idle, [1]), "irq": r["irq"]}


def over(r, idle, ks):
    """Cycles of some pass kinds beyond idle passes.

    Args:
        r: Parsed row.
        idle: Cycles of an idle pass at this node.
        ks: Pass kinds.

    Returns:
        Sum over ks of n * (cycles - idle).
    """
    return sum(r["kinds"][k][1] - r["kinds"][k][0] * idle for k in ks)


def node_figures(rows):
    """Figures of one node at one level.

    Args:
        rows: Parsed rows.

    Returns:
        Dict of figures (medians over the slots, pooled costs per kind).
    """
    idle = mean_cost(rows, 0)
    med = statistics.median
    per_req = [beyond_idle(r, idle) / r["requests"] for r in rows
               if r["requests"]]
    parts = {}
    for name in ("fetch", "inject", "full", "waiting", "irq"):
        v = [split(r, idle)[name] / r["requests"] for r in rows
             if r["requests"]]
        parts[name] = med(v) if v else None
    return {
        "gap": med(r["gap"] for r in rows if r["gap"] is not None),
        "passes_s": med(r["passes"] * 1e6 / r["us"] for r in rows),
        "requests_s": med(r["requests"] * 1e6 / r["us"] for r in rows),
        "idle": idle,
        "cost": [mean_cost(rows, k) for k in range(KINDS)],
        "share": [med(r["kinds"][k][0] / r["passes"] for r in rows)
                  for k in range(KINDS)],
        "per_req": med(per_req) if per_req else None,
        "parts": parts,
        "blocked_per_req": med(r["kinds"][2][0] / r["requests"]
                               for r in rows if r["requests"])
        if any(r["requests"] for r in rows) else None,
        "words2": (sum(r["words2"] for r in rows)
                   / max(1, sum(r["kinds"][k][0] for r in rows
                                for k in range(2 * STATES, KINDS)))),
    }


def mean_over(figs, f):
    """Mean of f(figures) over the nodes that give a value.

    Args:
        figs: List of node figures.
        f: Function figures -> number or None.

    Returns:
        The mean, or None.
    """
    v = [x for x in (f(g) for g in figs) if x is not None]
    return sum(v) / len(v) if v else None


def extra(g, k):
    """Mean extra cycles of a pass kind over an idle pass.

    Args:
        g: List of node figures.
        k: Pass kind.

    Returns:
        Cycles, or None if the kind never occurred.
    """
    return mean_over(g, lambda x: None if x["cost"][k] is None
                     else x["cost"][k] - x["idle"])


def main():
    """Print the tables for the given measurement directories."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("dirs", nargs="+", metavar="DIR[=LABEL]")
    ap.add_argument("--all", action="store_true",
                    help="all load levels instead of a selection")
    args = ap.parse_args()

    runs = []
    for d in args.dirs:
        path, _, label = d.partition("=")
        runs.append((label or Path(path).name, load(path)))

    levels = sorted({k for _, data in runs for k in data}, key=level_order)
    if not args.all:
        levels = [k for k in levels if k in SHOWN]

    figs = {}
    for label, data in runs:
        for key in levels:
            if key in data:
                figs[(label, key)] = [node_figures(rows)
                                      for rows in data[key].values()]

    print("## Budget per pass and per request (transit, mean over the nodes)\n")
    print("Gap = cycles per pass that are in no timed pass and no interrupt "
          "(jump back, half of the measurement); constant and small means "
          "everything is accounted for. Per request = all passes beyond an "
          "idle pass plus all interrupts, per request received.\n")
    print("| level | run | passes/s | requests/s | idle pass | gap/pass "
          "| per request | blocked passes per request |")
    print("|---|---|---:|---:|---:|---:|---:|---:|")
    for key in levels:
        for label, _ in runs:
            g = figs.get((label, key))
            if not g:
                continue
            print(f"| {level_name(key)} | {label} "
                  f"| {fmt(mean_over(g, lambda x: x['passes_s']))} "
                  f"| {fmt(mean_over(g, lambda x: x['requests_s']))} "
                  f"| {fmt(mean_over(g, lambda x: x['idle']), 1)} "
                  f"| {fmt(mean_over(g, lambda x: x['gap']), 1)} "
                  f"| {fmt(mean_over(g, lambda x: x['per_req']))} "
                  f"| {fmt(mean_over(g, lambda x: x['blocked_per_req']), 2)} |")

    print("\n## Cycles per pass by kind (transit, mean over the nodes)\n")
    print("Without the offset of the measurement and without interrupts. "
          "In brackets: share of all passes.\n")
    header = " | ".join(kind_name(k) for k in range(KINDS))
    print(f"| level | run | {header} |")
    print("|---|---|" + "---:|" * KINDS)
    for key in levels:
        for label, _ in runs:
            g = figs.get((label, key))
            if not g:
                continue
            cells = []
            for k in range(KINDS):
                c = mean_over(g, lambda x, k=k: x["cost"][k])
                s = mean_over(g, lambda x, k=k: x["share"][k])
                cells.append(f"{fmt(c)} ({100 * s:.2f} %)" if c is not None
                             else "--")
            print(f"| {level_name(key)} | {label} | " + " | ".join(cells) + " |")

    print("\n## Per request, by what the passes did (transit, mean over the nodes)\n")
    print("Cycles beyond idle passes per request received.\n")
    print("| level | run | fetch | inject | injector full | waiting | interrupts "
          "| total |")
    print("|---|---|---:|---:|---:|---:|---:|---:|")
    for key in levels:
        for label, _ in runs:
            g = figs.get((label, key))
            if not g:
                continue
            cells = [fmt(mean_over(g, lambda x, n=n: x["parts"][n]))
                     for n in ("fetch", "inject", "full", "waiting", "irq")]
            print(f"| {level_name(key)} | {label} | " + " | ".join(cells)
                  + f" | {fmt(mean_over(g, lambda x: x['per_req']))} |")

    print("\n## Extra cost of a pass over an idle one (transit, mean over the nodes)\n")
    print("What a waiting response, fetching one word, injecting one "
          "response, or finding the injector full adds to a pass.\n")
    print("| level | run | idle | +waiting | +1 word | +inject | +1 word +inject "
          "| due, full | words per 2+ pass |")
    print("|---|---|---:|---:|---:|---:|---:|---:|---:|")
    for key in levels:
        for label, _ in runs:
            g = figs.get((label, key))
            if not g:
                continue

            print(f"| {level_name(key)} | {label} "
                  f"| {fmt(mean_over(g, lambda x: x['idle']), 1)} "
                  f"| {fmt(extra(g, 1))} | {fmt(extra(g, 5))} "
                  f"| {fmt(extra(g, 3))} | {fmt(extra(g, 7))} "
                  f"| {fmt(extra(g, 2))} "
                  f"| {fmt(mean_over(g, lambda x: x['words2']), 2)} |")


if __name__ == "__main__":
    main()
