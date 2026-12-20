#!/usr/bin/env python3
"""Evaluate the cycle accounting of the transit nodes (cycles.csv).

    python3 tools/analyze_cycles.py DIR[=LABEL] [DIR[=LABEL] ...]

DIR is a measurement directory of tools/longrun.py --cycles; LABEL
names it in the tables (default: the directory name). Several
directories side by side give the 1:1 comparison, e.g.

    python3 tools/analyze_cycles.py measurements/cycles-pio=pio \\
                                    measurements/cycles-spiirq=spi-irq

What the firmware delivers per node and slot (common/cycles.h):

* per IRQ number: count and handler cycles (SysTick around the
  original handler, nested interrupts taken out)
* net_receive() with and without a word, net_inject(): count and
  cycles, interrupts inside taken out
* SPI transports: words forwarded and delivered locally by the CPU
* the calibration: rd (offset of a timed call), rt (an empty interrupt
  as the thread in flash sees it, without the shim) and ge (what the
  shim measures for an empty handler); see common/cycles.h

Corrected here:

* timed call: cycles - n * rd
* interrupt: n * rt + handler cycles - n * ge, i.e. entry and exit as
  the hardware costs them without the shim, plus the handler itself

Only error-free slots count. Per level the median over the slots of a
node, then the mean over the 14 nodes; "max" is the node with the most
transport cycles.
"""

import argparse
import collections
import csv
import statistics
import sys
from pathlib import Path

from cubelog import SLOT_SEND_MS

# IRQ numbers of the RP2040 (datasheet 2.3.2).
IRQ_NAMES = {
    0: "TIMER_0", 1: "TIMER_1", 2: "TIMER_2", 3: "TIMER_3", 4: "PWM",
    5: "USBCTRL", 6: "XIP", 7: "PIO0_0", 8: "PIO0_1", 9: "PIO1_0",
    10: "PIO1_1", 11: "DMA_0", 12: "DMA_1", 13: "IO_BANK0", 14: "IO_QSPI",
    15: "SIO_PROC0", 16: "SIO_PROC1", 17: "CLOCKS", 18: "SPI0", 19: "SPI1",
    20: "UART0", 21: "UART1", 22: "ADC", 23: "I2C0", 24: "I2C1", 25: "RTC",
}
TRANSPORT_IRQS = (7, 9)       # PIO0_IRQ_0 receivers, PIO1_IRQ_0 master (spi-irq)
WINDOW_S = SLOT_SEND_MS / 1000  # send window: all traffic of a slot falls into it


def irq_name(n):
    """Name of an IRQ number.

    Args:
        n: IRQ number 0..31.

    Returns:
        Name like 'PIO0_0'; 26..31 are the spare user IRQs ('USER_26').
    """
    return IRQ_NAMES.get(n, f"USER_{n}")


def pair(text):
    """Parse 'n,c' into two integers.

    Args:
        text: Field value.

    Returns:
        (n, c).
    """
    n, c = text.split(",")
    return int(n), int(c)


def parse_row(r):
    """Turn one line of cycles.csv into corrected numbers.

    Args:
        r: Dict of the csv line.

    Returns:
        Dict with the corrected cycle counts, or None if incomplete.
    """
    try:
        rd, rt, rtr, rts, ge, base, baser = (int(x) for x in r["cyc_cal"].split(","))
        us = int(r["cyc_us"])
        clk = int(r["cyc_clk"])
        hit_n, hit_c = pair(r["cyc_rx"])
        miss_n, miss_c = pair(r["cyc_miss"])
        inj_n, inj_c = pair(r["cyc_inj"])
    except (KeyError, ValueError):
        return None

    irqs = {}
    if r["cyc_irq"] not in ("", "-"):
        for part in r["cyc_irq"].split(";"):
            num, n, c = (int(x) for x in part.split(":"))
            irqs[num] = (n, n * rt + c - n * ge, c)

    fwd = None if r["net_fwd"] in ("", "-") else int(r["net_fwd"])
    local = None if r["net_local"] in ("", "-") else int(r["net_local"])

    return {
        "cal": dict(rd=rd, rt=rt, rtr=rtr, rts=rts, ge=ge, base=base, baser=baser),
        "clk": clk, "us": us,
        "hit": (hit_n, hit_c - hit_n * rd),
        "miss": (miss_n, miss_c - miss_n * rd),
        "inj": (inj_n, inj_c - inj_n * rd), "irqs": irqs,
        "steal": int(r["cyc_steal"]), "nested": int(r["cyc_nested"]),
        "fwd": fwd, "local": local,
        "xip_miss": (int(r["xip_acc"]) - int(r["xip_hit"])
                     if r.get("xip_acc") and r.get("xip_hit") else None),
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
        sys.exit(f"{f}: missing (run tools/longrun.py with --cycles)")
    with open(f, newline="") as fh:
        for r in csv.DictReader(fh):
            if r["status"] != "ok":
                continue
            p = parse_row(r)
            if p is None:
                continue
            out[(r["route"], int(r["offered"]))][r["board"]].append(p)
    return out


def median_of(rows, f):
    """Median of f(row) over the rows that give a value.

    Args:
        rows: Parsed rows.
        f: Function row -> number or None.

    Returns:
        The median, or None if no row gives a value.
    """
    v = [x for x in (f(r) for r in rows) if x is not None]
    return statistics.median(v) if v else None


def per_s(r, x):
    """Rate per second over the accounted stretch of a row.

    Args:
        r: Parsed row.
        x: Count or cycles in that stretch.

    Returns:
        x per second.
    """
    return x * 1e6 / r["us"]


def tirq(r, key):
    """Sum over the transport IRQs (PIO0_0, PIO1_0).

    Args:
        r: Parsed row.
        key: 0 = count, 1 = true cycles, 2 = raw handler cycles.

    Returns:
        The sum.
    """
    return sum(r["irqs"].get(i, (0, 0, 0))[key] for i in TRANSPORT_IRQS)


def work(r, idle):
    """Cycles the transport works in the slot, without its idle polling.

    Fetching and injecting words plus its interrupts. A call of
    net_receive() that finds nothing costs @p idle when there is truly
    nothing to do; whatever it costs beyond that is work too -- with
    polling (spi) the forwarding happens in exactly those calls.

    Args:
        r: Parsed row.
        idle: Cycles of an idle net_receive() call at this node.

    Returns:
        Cycles.
    """
    extra = r["miss"][1] - r["miss"][0] * idle
    return r["hit"][1] + r["inj"][1] + tirq(r, 1) + max(extra, 0)


def idle_miss(rows):
    """Cycles of an idle net_receive() call: the cheapest slot of a node.

    Args:
        rows: Parsed rows of one node (all levels).

    Returns:
        Cycles per call.
    """
    v = [r["miss"][1] / r["miss"][0] for r in rows if r["miss"][0]]
    return min(v) if v else 0.0


def words(r):
    """Words the node's CPU handled (SPI) or received (PIO).

    Args:
        r: Parsed row.

    Returns:
        Number of words.
    """
    if r["fwd"] is None:
        return r["hit"][0]
    return r["fwd"] + r["local"]


def mean_of(figs, name):
    """Mean of one figure over the nodes that have it.

    Args:
        figs: Dict node -> figures (node_figures()).
        name: Key of the figure.

    Returns:
        The mean, or None.
    """
    v = [f[name] for f in figs.values() if f[name] is not None]
    return sum(v) / len(v) if v else None


def node_figures(rows, idle):
    """Per-slot figures of one node, as the median over its slots.

    Args:
        rows: Parsed rows of one node and level.
        idle: Cycles of an idle net_receive() call at this node
            (idle_miss()).

    Returns:
        Dict of medians: interrupts/s per IRQ, cycles/s of the
        transport, cycles per word and per call.
    """
    med = (lambda f: median_of(rows, f))

    nums = sorted({i for r in rows for i in r["irqs"]})
    fig = {
        "irq_s": {i: med(lambda r, i=i: per_s(r, r["irqs"].get(i, (0, 0, 0))[0]))
                  for i in nums},
        "irq_cyc_s": {i: med(lambda r, i=i: per_s(r, r["irqs"].get(i, (0, 0, 0))[1]))
                      for i in nums},
        "irq_all_s": med(lambda r: per_s(r, sum(v[0] for v in r["irqs"].values()))),
        "irq_tr_s": med(lambda r: tirq(r, 0) / WINDOW_S),
        "steal_s": med(lambda r: per_s(r, r["steal"])),
        "work_s": med(lambda r: work(r, idle) / WINDOW_S),
        "words_s": med(lambda r: words(r) / WINDOW_S),
        "fwd_s": med(lambda r: None if r["fwd"] is None else per_s(r, r["fwd"])),
        "local_s": med(lambda r: per_s(r, r["hit"][0])),
        "inj_s": med(lambda r: per_s(r, r["inj"][0])),
        "hit_cyc": med(lambda r: r["hit"][1] / r["hit"][0] if r["hit"][0] else None),
        "miss_cyc": med(lambda r: r["miss"][1] / r["miss"][0] if r["miss"][0] else None),
        "inj_cyc": med(lambda r: r["inj"][1] / r["inj"][0] if r["inj"][0] else None),
        "isr_per_irq": med(lambda r: (tirq(r, 1) / tirq(r, 0)) if tirq(r, 0) else None),
        "words_per_irq": med(lambda r: (words(r) / r["irqs"][7][0])
                             if r["fwd"] is not None and r["irqs"].get(7, (0,))[0]
                             else None),
        "cyc_per_word": med(lambda r: work(r, idle) / words(r) if words(r) else None),
        "idle": idle,
        "xip_miss": med(lambda r: r["xip_miss"]),
        "xip_per_req": med(lambda r: r["xip_miss"] / r["hit"][0]
                           if r["xip_miss"] is not None and r["hit"][0] else None),
        "clk": rows[0]["clk"],
    }
    return fig


def fmt(v, nd=0):
    """Format a number for a table cell.

    Args:
        v: Value or None.
        nd: Decimal places.

    Returns:
        String; '--' for None.
    """
    if v is None:
        return "--"
    if nd == 0:
        return f"{v:,.0f}".replace(",", " ")
    return f"{v:.{nd}f}"


def level_name(key):
    """Readable load level.

    Args:
        key: (route, offered).

    Returns:
        E.g. 'balanced 140000' or 'e-cube max'.
    """
    route, off = key
    return f"{route} {off if off else 'max'}"


def level_order(key):
    """Sort key: routing, then offered load with max last.

    Args:
        key: (route, offered).

    Returns:
        Tuple for sorted().
    """
    return (key[0], key[1] or 10 ** 9)


def idle_table(data):
    """Idle net_receive() cost per node, over all levels.

    Args:
        data: Result of load().

    Returns:
        Dict node -> cycles per idle call.
    """
    per_node = collections.defaultdict(list)
    for per in data.values():
        for a, rows in per.items():
            per_node[a].extend(rows)
    return {a: idle_miss(rows) for a, rows in per_node.items()}


def summary(data):
    """Figures per level: mean over the nodes and the busiest node.

    Args:
        data: Result of load().

    Returns:
        Dict (route, offered) -> (mean figures, busiest node, its figures).
    """
    idle = idle_table(data)
    out = {}
    for key, per in data.items():
        figs = {a: node_figures(rows, idle[a]) for a, rows in per.items() if rows}
        if not figs:
            continue

        m = {k: mean_of(figs, k) for k in figs[next(iter(figs))]
             if not isinstance(figs[next(iter(figs))][k], dict) and k != "clk"}
        nums = sorted({i for f in figs.values() for i in f["irq_s"]})
        m["irq_s"] = {i: sum(f["irq_s"].get(i) or 0 for f in figs.values()) / len(figs)
                      for i in nums}
        m["irq_cyc_s"] = {i: sum(f["irq_cyc_s"].get(i) or 0 for f in figs.values())
                          / len(figs) for i in nums}
        m["clk"] = figs[next(iter(figs))]["clk"]
        top = max(figs, key=lambda a: figs[a]["work_s"] or 0)
        out[key] = (m, top, figs[top])
    return out


def calibration(data):
    """Median calibration over all rows.

    Args:
        data: Result of load().

    Returns:
        Dict rd, rt, rtr, rts, ge, base, baser, or None.
    """
    cals = [r["cal"] for per in data.values() for rs in per.values() for r in rs]
    if not cals:
        return None
    return {k: statistics.median(c[k] for c in cals) for k in cals[0]}


def main():
    """Print the tables as Markdown.

    Returns:
        0.
    """
    ap = argparse.ArgumentParser(description="Evaluate cycles.csv")
    ap.add_argument("runs", nargs="+", help="DIR or DIR=LABEL")
    args = ap.parse_args()

    runs = []
    for spec in args.runs:
        d, _, label = spec.partition("=")
        runs.append((label or Path(d).name, load(d)))

    print("## Calibration (cycles, median)\n")
    print("| run | rd | rt | rtr | rts | ge | base | baser |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|")
    for label, data in runs:
        c = calibration(data)
        if c:
            print(f"| {label} | " + " | ".join(fmt(c[k]) for k in
                                                ("rd", "rt", "rtr", "rts", "ge", "base", "baser"))
                  + " |")
    print()

    sums = [(label, summary(data)) for label, data in runs]
    levels = sorted({k for _, s in sums for k in s}, key=level_order)

    print("## Transport work per second and per word (transit, mean over the nodes)\n")
    print("Work = fetching and injecting words + transport interrupts "
          "(PIO0_0, PIO1_0) with entry and exit + whatever an empty "
          "net_receive() costs beyond its idle cost (polling forwards "
          "there). Per second of the send window; share = of the clock "
          "in the send window. Words = handled by the CPU (SPI) or "
          "received locally (PIO).\n")
    print("| level | run | words/s | transport IRQs/s | work cycles/s | share | "
          "max node | cycles/word |")
    print("|---|---|---:|---:|---:|---:|---:|---:|")
    for k in levels:
        for label, s in sums:
            if k not in s:
                continue
            m, top, tf = s[k]
            print(f"| {level_name(k)} | {label} | {fmt(m['words_s'])} | "
                  f"{fmt(m['irq_tr_s'])} | {fmt(m['work_s'])} | "
                  f"{fmt(100 * m['work_s'] / m['clk'], 2)} % | "
                  f"{top}: {fmt(100 * tf['work_s'] / tf['clk'], 2)} % | "
                  f"{fmt(m['cyc_per_word'], 1)} |")
    print()

    print("## Cycles per call (transit, mean over the nodes)\n")
    print("Receive without = mean cost of an empty net_receive() call; idle "
          "= the cheapest slot of the node, i.e. what every pass of the "
          "main loop pays for the transport.\n")
    print("| level | run | receive with word | receive without | idle | inject | "
          "transport IRQ (incl. entry/exit) | words per PIO0 IRQ |")
    print("|---|---|---:|---:|---:|---:|---:|---:|")
    for k in levels:
        for label, s in sums:
            if k not in s:
                continue
            m = s[k][0]
            print(f"| {level_name(k)} | {label} | {fmt(m['hit_cyc'], 1)} | "
                  f"{fmt(m['miss_cyc'], 1)} | {fmt(m['idle'], 1)} | "
                  f"{fmt(m['inj_cyc'], 1)} | "
                  f"{fmt(m['isr_per_irq'], 1)} | {fmt(m['words_per_irq'], 2)} |")
    print()

    if any(m[0]["xip_miss"] is not None for _, s in sums for m in s.values()):
        print("## XIP cache misses per slot (transit, mean over the nodes)\n")
        print("Counted for both cores; core 1 runs the same report loop in "
              "every transport.\n")
        print("| level | run | misses/slot | per local word |")
        print("|---|---|---:|---:|")
        for k in levels:
            for label, s in sums:
                if k in s and s[k][0]["xip_miss"] is not None:
                    m = s[k][0]
                    print(f"| {level_name(k)} | {label} | {fmt(m['xip_miss'])} | "
                          f"{fmt(m['xip_per_req'], 2)} |")
        print()

    print("## Interrupts of core 0 per second (transit, mean over the nodes)\n")
    nums = sorted({i for _, s in sums for v in s.values() for i in v[0]["irq_s"]})
    print("Over the whole slot (USB and timer run all the time, the transport "
          "IRQs only in the send window).\n")
    print("| level | run | all | " + " | ".join(irq_name(i) for i in nums)
          + " | max node (transport IRQs/s in the send window) |")
    print("|---|---|---:|" + "---:|" * len(nums) + "---:|")
    for k in levels:
        for label, s in sums:
            if k not in s:
                continue
            m, top, tf = s[k]
            print(f"| {level_name(k)} | {label} | {fmt(m['irq_all_s'])} | "
                  + " | ".join(fmt(m["irq_s"].get(i)) for i in nums)
                  + f" | {top}: {fmt(tf['irq_tr_s'])} |")
    print()

    print("## Interrupt cycles per second by source (transit, mean over the nodes)\n")
    print("| level | run | " + " | ".join(irq_name(i) for i in nums) + " |")
    print("|---|---|" + "---:|" * len(nums))
    for k in levels:
        for label, s in sums:
            if k not in s:
                continue
            m = s[k][0]
            print(f"| {level_name(k)} | {label} | "
                  + " | ".join(fmt(m["irq_cyc_s"].get(i)) for i in nums) + " |")
    print()

    print("## Per node at the highest level of each routing\n")
    print("Inputs = popcount of the address (directed cube). Handler = "
          "cycles of PIO0_IRQ_0 per interrupt with entry and exit.\n")
    print("| level | run | node | inputs | transport IRQs/s | words/IRQ | "
          "handler | idle receive | cycles/word | share |")
    print("|---|---|---|---:|---:|---:|---:|---:|---:|---:|")
    for route in sorted({k[0] for k in levels}):
        ks = [k for k in levels if k[0] == route]
        top = max(ks, key=lambda k: k[1] or 10 ** 9)
        for label, data in runs:
            per = data.get(top, {})
            idle = idle_table(data)
            for a in sorted(per):
                f = node_figures(per[a], idle[a])
                print(f"| {level_name(top)} | {label} | {a} | {a.count('1')} | "
                      f"{fmt(f['irq_tr_s'])} | {fmt(f['words_per_irq'], 2)} | "
                      f"{fmt(f['isr_per_irq'], 1)} | {fmt(f['idle'], 1)} | "
                      f"{fmt(f['cyc_per_word'], 1)} | "
                      f"{fmt(100 * f['work_s'] / f['clk'], 2)} % |")
    print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
