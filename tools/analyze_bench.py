#!/usr/bin/env python3
"""Analysis of the single-path benchmark.

Reads the recorded console output of all boards and assembles a
measurement series over all 152 directed paths from it.

The path enumeration appears here a second time -- on purpose. It is
the only agreement between sixteen independently running boards; an
independent re-implementation notices when the firmware means
something other than what is expected here.
"""

import csv
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import SLOT_SEND_MS, addr, fields, version_text  # noqa: E402

DIMS = 4
SINK = 0xF


# ------------------------------------------------------------
# Path enumeration -- mirror of common/bench.h
# ------------------------------------------------------------

def free_dims(a):
    """Free dimensions of an address, ascending (like bench_free_dims()).

    Args:
        a: Address 0..15.

    Returns:
        List of the dimensions whose bit is 0.
    """
    return [d for d in range(DIMS) if not (a >> d) & 1]


def tuples(pool, k):
    """Ordered k-tuples in the same rank order as bench_tuple().

    Args:
        pool: Selection (free dimensions).
        k: Length of the tuples.

    Returns:
        List of all tuples, index = rank.
    """
    out = []
    n = 1
    for i in range(k):
        n *= len(pool) - i
    for rank in range(n):
        work = list(pool)
        r = rank
        pick = []
        for _ in range(k):
            sel = r % len(work)
            r //= len(work)
            pick.append(work.pop(sel))
        out.append(pick)
    return out


def token_for(a, dim):
    """Token index of a in dimension dim (like token_for() in packet.h).

    Args:
        a: Address in front of the edge.
        dim: Dimension of the edge.

    Returns:
        Token index, or DIMS if dim is not an output.
    """
    index = 0
    for d in range(DIMS):
        if (a >> d) & 1:
            continue
        if d == dim:
            return index
        index += 1
    return DIMS


def local_token(a):
    """Token for local delivery at a.

    Args:
        a: Address.

    Returns:
        Number of outputs.
    """
    return sum(1 for d in range(DIMS) if not (a >> d) & 1)


def build_paths():
    """All 152 paths in the order of bench_path_at().

    Returns:
        List of dicts with start, target, hops, dims, nodes, tokens_used.
    """
    paths = []
    for a in range(16):
        pool = free_dims(a)
        for k in range(1, len(pool) + 1):
            for dims in tuples(pool, k):
                nodes = [a]
                x = a
                for d in dims:
                    x |= 1 << d
                    nodes.append(x)
                used = k if x == SINK else k + 1
                paths.append({
                    "start": a,
                    "target": x,
                    "hops": k,
                    "dims": dims,
                    "nodes": nodes,
                    "tokens_used": used,
                })
    return paths


PATHS = build_paths()


def path_str(p):
    """Path as text.

    Args:
        p: Path from PATHS.

    Returns:
        e.g. '0000>0010>0011'.
    """
    return ">".join(addr(n) for n in p["nodes"])


# ------------------------------------------------------------
# Reading the logs
# ------------------------------------------------------------

# Every line containing this belongs to the restart of the benchmark:
# the boot output of the nodes and the restart marker of the source.
MODE_NAMES = ("Single-path benchmark", "Einzelpfad-Benchmark")


def parse(directory):
    """Read the logs of a measurement directory, per board from the last restart.

    Args:
        directory: Measurement directory with <address>.log per board.

    Returns:
        Tuple (meas, tx, stray, header, whole): BENCH lines per slot,
        BENCHTX lines per slot, list of the BENCHSTRAY lines, per board
        whether it was read from a restart, and boards without a
        restart marker.
    """
    meas = {}          # slot -> list of measurements
    tx = {}            # slot -> list of sender reports
    stray = []
    header = {}
    whole = []         # boards without a recognisable restart

    for file in sorted(Path(directory).glob("*.log")):
        node = file.stem
        raw_lines = file.read_text(errors="replace").splitlines()

        # ------------------------------------------------------
        # Only analyze from the last restart on
        # ------------------------------------------------------
        #
        # Before the reset the clocks of the boards do NOT run in
        # sync -- each one last started at a different time. The
        # same slot number then means different moments on two
        # boards, and exactly that creates the impression that a
        # node intercepts foreign traffic.
        #
        # The nodes report with their banner after the reset; the
        # source, which does not reset along, writes a marker of its
        # own.
        last = -1
        for i, z in enumerate(raw_lines):
            if any(name in z for name in MODE_NAMES):
                last = i
        raw_lines = raw_lines[last + 1:]
        header[node] = "from restart" if last >= 0 else "whole"
        if last < 0:
            whole.append(node)

        for line in raw_lines:
            line = line.strip()

            if line.startswith("BENCH "):
                f = fields(line)
                slot = int(f["slot"])
                meas.setdefault(slot, []).append({
                    "reporter": node,
                    "pass": int(f["pass"]),
                    "received": int(f["received"]),
                    "sent": int(f["sent"]),
                    "gaps": int(f["gaps"]),
                    "first": int(f.get("first", -1)),
                    "path": f.get("path", ""),
                })
            elif line.startswith("BENCHTX "):
                f = fields(line)
                slot = int(f["slot"])
                tx.setdefault(slot, []).append({
                    "reporter": node,
                    "pass": int(f["pass"]),
                    "sent": int(f["sent"]),
                    "full": int(f["full"]),
                    "loops": int(f["loops"]),
                })
            elif line.startswith("BENCHSTRAY "):
                f = fields(line)
                stray.append({
                    "reporter": node,
                    "slot": int(f["slot"]),
                    "n": int(f["n"]),
                    "markers": int(f["markers"], 16),
                    "path": f.get("path", ""),
                })

    return meas, tx, stray, header, whole


# ------------------------------------------------------------
# Analysis
# ------------------------------------------------------------

def markers_text(mask):
    """Bit mask of sender markers as text.

    Args:
        mask: Bit mask over the addresses.

    Returns:
        Addresses, comma separated.
    """
    return ",".join(addr(m) for m in range(16) if mask >> m & 1)


def main():
    """Print the analysis and write benchmark.csv.

    Returns:
        0 on success, 1 without usable measurements.
    """
    if len(sys.argv) < 2:
        print("Usage: analyze_bench.py <directory> [send_window_ms]")
        return 1

    directory = sys.argv[1]
    send_ms = int(sys.argv[2]) if len(sys.argv) > 2 else SLOT_SEND_MS
    window = send_ms / 1000.0

    meas, tx, stray, header, whole = parse(directory)

    print()
    print("=" * 72)
    print("Single-path benchmark of the directed 4D hypercube")
    print("=" * 72)
    print(f"{len(PATHS)} paths, send window {send_ms} ms per slot")
    print("\n".join(version_text(directory)))
    print(f"{len(header)} board(s) delivered: "
          f"{', '.join(sorted(header))}")
    if whole:
        print(f"no restart marker in the log, used whole: "
              f"{', '.join(sorted(whole))}")
        print("  Harmless as long as 'bench run' discarded the lead time")
        print("  -- otherwise lines from before the reset could be in it,")
        print("  whose slot numbers belong to a different clock.")
    print()

    rows = []
    missing = []
    broken = []

    for slot, p in enumerate(PATHS):
        entries = meas.get(slot, [])
        target = addr(p["target"])

        # Only the TARGET node may report -- anything else would be an
        # error in the schedule, not in the measurement.
        own = [e for e in entries if e["reporter"] == target]

        if not own:
            missing.append(slot)
            continue

        rates = [e["received"] / window for e in own]
        losses = [max(0, e["sent"] - e["received"]) for e in own]
        gaps = sum(e["gaps"] for e in own)
        received = sum(e["received"] for e in own)

        txe = [t for t in tx.get(slot, []) if t["reporter"] == addr(p["start"])]
        sender_sent = sum(t["sent"] for t in txe)
        full = sum(t["full"] for t in txe)
        loops = sum(t["loops"] for t in txe)

        z = {
            "slot": slot,
            "from": addr(p["start"]),
            "to": target,
            "hops": p["hops"],
            "path": path_str(p),
            "measurements": len(own),
            "rate": statistics.median(rates),
            "rate_min": min(rates),
            "rate_max": max(rates),
            "received": received,
            "loss": sum(losses),
            "gaps": gaps,
            "first_seq": max((e["first"] for e in own), default=-1),
            "sender_sent": sender_sent,
            "full_share": (full / loops) if loops else 0.0,
        }
        rows.append(z)

        if z["rate"] == 0 or z["loss"] or z["gaps"]:
            broken.append(z)

    # ---------------- Summary ----------------

    measured = len(rows)
    clean = measured - len(broken)

    print(f"measured {measured} of {len(PATHS)} paths, "
          f"{clean} of them without loss and without gap")

    if missing:
        targets = sorted({addr(PATHS[s]['target']) for s in missing})
        print(f"no measurement: {len(missing)} slots -- target nodes "
              f"{', '.join(targets)} reported nothing "
              f"(not on USB or output lost)")
    print()

    if not rows:
        print("No usable measurements.")
        return 1

    # ---------------- by hop count ----------------

    print("Throughput by path length")
    print("-" * 72)
    print(f"{'hops':>4}  {'paths':>6}  {'median':>10}  {'min':>10}  "
          f"{'max':>10}   packets/s")
    for h in range(1, 5):
        g = [z for z in rows if z["hops"] == h and z["rate"] > 0]
        if not g:
            continue
        r = [z["rate"] for z in g]
        print(f"{h:>4}  {len(g):>6}  {statistics.median(r):>10.0f}  "
              f"{min(r):>10.0f}  {max(r):>10.0f}")
    print()

    # ---------------- by kind of end points ----------------
    #
    # The most revealing cut. A transit stage first buffers the whole
    # packet and then shifts it over the internal link to the router
    # -- storing twice instead of passing through. The sink does not
    # do that, it is a bare receive SM. What that costs shows here.

    print("Throughput by kind of end points")
    print("-" * 72)
    print(f"{'from':<10}{'to':<10}{'paths':>6}  {'median':>10}  "
          f"{'min':>10}  {'max':>10}")
    for st, sf in (("source", lambda z: z["from"] == "0000"),
                   ("transit", lambda z: z["from"] != "0000")):
        for zt, zf in (("sink", lambda z: z["to"] == "1111"),
                       ("transit", lambda z: z["to"] != "1111")):
            g = [z for z in rows if sf(z) and zf(z) and z["rate"] > 0]
            if not g:
                continue
            r = [z["rate"] for z in g]
            print(f"{st:<10}{zt:<10}{len(g):>6}  "
                  f"{statistics.median(r):>10.0f}  {min(r):>10.0f}  "
                  f"{max(r):>10.0f}")
    print()

    # ---------------- source -> sink separately ----------------

    qs = [z for z in rows if z["from"] == "0000" and z["to"] == "1111"]
    kk = [z for z in rows if not (z["from"] == "0000" and z["to"] == "1111")]

    for name, group in (("source -> sink (24 routes)", qs),
                        ("node to node", kk)):
        g = [z for z in group if z["rate"] > 0]
        if not g:
            continue
        r = [z["rate"] for z in g]
        print(f"{name}: {len(g)} paths, median {statistics.median(r):.0f} "
              f"packets/s, range {min(r):.0f} to {max(r):.0f}")
    print()

    # ---------------- outliers ----------------

    fast = sorted(rows, key=lambda z: -z["rate"])[:5]
    slow = sorted([z for z in rows if z["rate"] > 0],
                  key=lambda z: z["rate"])[:5]

    print("Fastest paths")
    for z in fast:
        print(f"  {z['path']:<26} {z['rate']:>9.0f} packets/s")
    print("Slowest paths")
    for z in slow:
        print(f"  {z['path']:<26} {z['rate']:>9.0f} packets/s")
    print()

    # ---------------- anomalies ----------------

    if broken:
        print("Anomalies")
        print("-" * 72)
        for z in broken:
            reason = []
            if z["rate"] == 0:
                reason.append("nothing arrived")
            if z["loss"]:
                reason.append(f"{z['loss']} lost")
            if z["gaps"]:
                reason.append(f"{z['gaps']} gaps")
            if z["first_seq"] > 0:
                reason.append(f"start missing (first no. {z['first_seq']})")
            print(f"  slot {z['slot']:>3}  {z['path']:<26} "
                  f"{', '.join(reason)}  (sender reports "
                  f"{z['sender_sent']})")
        print()
    else:
        print("No path with loss, gap or failure.")
        print()

    if stray:
        print("Foreign traffic (a node got delivered what was not "
              "meant for it)")
        print("-" * 72)
        for s in sorted(stray, key=lambda s: s["slot"])[:40]:
            print(f"  slot {s['slot']:>3}  node {s['reporter']}  "
                  f"n={s['n']:<8} markers {markers_text(s['markers'])}"
                  f"  (path {s['path']})")
        if len(stray) > 40:
            print(f"  ... and {len(stray) - 40} more")
        print()
    else:
        print("No node saw foreign traffic.")
        print()

    # ---------------- bottleneck ----------------

    not_full = [z for z in rows if z["rate"] > 0 and z["full_share"] < 0.5
                and z["sender_sent"]]
    if not_full:
        print(f"WARNING: for {len(not_full)} paths the sender found room "
              f"in its FIFO in most passes -- either the CPU limits there, "
              f"or its passes are not much shorter than a packet on the link "
              f"(polling). Compare their rate with the other paths.")
        print()

    # ---------------- CSV ----------------

    csv_file = Path(directory) / "benchmark.csv"
    with csv_file.open("w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    print(f"Complete table: {csv_file}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
