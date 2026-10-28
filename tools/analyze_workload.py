#!/usr/bin/env python3
"""Analysis of the workload (request -> response).

Brings together three views per slot -- the source (WLTX), every
transit node (WLNODE) and the sink (WLRX) -- and compares the carried
load with the offered load, per routing strategy.

The route table is read from common/workload.h, not copied: so the
model recomputes exactly what the firmware runs.
"""

import csv
import re
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import (ROOT, SLOT_SEND_MS, addr, fields, numbers,  # noqa: E402
                     log_lines, version_text)

T = list(range(1, 15))

# Capacities from the single-path benchmark (packets/s)
CAP_SRC = 78000       # source -> transit
CAP_IN = 75000        # transit -> transit (input stage)
CAP_SINK = 145000     # transit -> sink
CAP_ROUTER = 145000   # internal link of a node



# ------------------------------------------------------------
# Routes and model
# ------------------------------------------------------------

def read_table(name):
    """Read a route table from common/workload.h.

    Args:
        name: Marker in the comment, e.g. 'WL_TABLE_REQUEST'.

    Returns:
        Dict node -> list of four dimensions.
    """
    text = (ROOT / "common" / "workload.h").read_text()
    block = text.split(name, 1)[1].split("};", 1)[0]
    tab = {}
    for m in re.finditer(r"\{\s*(\d),\s*(\d),\s*(\d),\s*(\d)\s*\},\s*"
                         r"/\*\s*([01]{4})", block):
        tab[int(m.group(5), 2)] = [int(m.group(i)) for i in range(1, 5)]
    return tab


def routes(strategy):
    """Routes of all requests and responses of a strategy.

    Args:
        strategy: 'e-cube' or 'balanced'.

    Returns:
        Tuple (requests, responses), each a dict node -> dimension sequence.
    """
    if strategy == "e-cube":
        rq = {x: [d for d in range(4) if x >> d & 1] for x in T}
        rs = {x: [d for d in range(4) if not x >> d & 1] for x in T}
    else:
        a, b = read_table("WL_TABLE_REQUEST"), read_table("WL_TABLE_RESPONSE")
        rq = {x: a[x][:bin(x).count("1")] for x in T}
        rs = {x: b[x][:4 - bin(x).count("1")] for x in T}
    return rq, rs


def path(a, dims):
    """Node sequence of a route.

    Args:
        a: Start node.
        dims: Dimension sequence.

    Returns:
        List of the nodes from start to target.
    """
    p = [a]
    for d in dims:
        a |= 1 << d
        p.append(a)
    return p


def model(strategy):
    """Highest sustainable transaction rate and the limiting element.

    Computes with the capacities from the single-path benchmark (CAP_*)
    and uniformly distributed targets.

    Args:
        strategy: 'e-cube' or 'balanced'.

    Returns:
        Tuple (rate, element): transactions/s and the edge or router
        that is full first.
    """
    rq, rs = routes(strategy)
    edge, router = {}, {}
    for x in T:
        for p in (path(0, rq[x]), path(x, rs[x])):
            for u, v in zip(p, p[1:]):
                edge[(u, v)] = edge.get((u, v), 0) + 1 / 14
            for n in p:
                if n not in (0, 15):
                    router[n] = router.get(n, 0) + 1 / 14
    limits = []
    for (u, v), load in edge.items():
        cap = CAP_SINK if v == 15 else (CAP_SRC if u == 0 else CAP_IN)
        limits.append((cap / load, f"edge {addr(u)}>{addr(v)}"))
    for n, load in router.items():
        limits.append((CAP_ROUTER / load, f"router {addr(n)}"))
    limits.sort()
    return limits[0]


# ------------------------------------------------------------
# Logs
# ------------------------------------------------------------


def read_reports(directory):
    """Read the slot reports sorted by slot.

    Key (epoch, pass, slot); epoch is 0, except for raw logs of
    longrun.py.

    Args:
        directory: Measurement directory.

    Returns:
        Tuple (source, nodes, sink): WLTX per slot, WLNODE per slot and
        node, WLRX per slot.
    """
    source, nodes, sink = {}, {}, {}
    for _, epoch, z in log_lines(directory, ("WLTX ", "WLNODE ", "WLRX ")):
        f = fields(z)
        try:
            key = (epoch or 0, int(f["pass"]), int(f["slot"]))
            if z.startswith("WLTX "):
                f["targets"] = numbers(f["targets"])
                source[key] = f
            elif z.startswith("WLNODE "):
                nodes.setdefault(key, {})[int(f["node"], 2)] = f
            else:
                for k in ("responses", "gaps", "first", "inputs"):
                    f[k] = numbers(f[k])
                sink[key] = f
        except (KeyError, ValueError):
            continue    # truncated line while reconnecting
    return source, nodes, sink


def main():
    """Print the analysis and write workload.csv.

    Returns:
        0 on success, 1 without usable slots.
    """
    if len(sys.argv) < 2:
        print("Usage: analyze_workload.py <directory> [send_window_ms]")
        return 1

    directory = sys.argv[1]
    window = (int(sys.argv[2]) if len(sys.argv) > 2 else SLOT_SEND_MS) / 1000.0

    source, nodes, sink = read_reports(directory)
    keys = sorted(set(source) & set(sink))

    print()
    print("=" * 78)
    print("Workload: request (source -> node) -> response (node -> sink)")
    print("=" * 78)
    print(f"{len(keys)} complete slots (source and sink), "
          f"send window {window*1000:.0f} ms")
    print("\n".join(version_text(directory)))

    missing_nodes = sorted({addr(x) for k in keys for x in T
                            if x not in nodes.get(k, {})})
    if missing_nodes:
        print(f"no node report in at least one slot: "
              f"{', '.join(missing_nodes)}")
    print()

    if not keys:
        print("No usable slots.")
        return 1

    rows = []
    for key in keys:
        q, s, kn = source[key], sink[key], nodes.get(key, {})
        Q = q["targets"]                    # sent to nodes 1..14
        S = s["responses"]                  # received from nodes 1..14
        R = [int(kn[x]["requests"]) if x in kn else None for x in T]
        A = [int(kn[x]["responses"]) if x in kn else None for x in T]

        known = [i for i in range(14) if R[i] is not None]
        loss_req = sum(Q[i] - R[i] for i in known)
        loss_resp = sum(A[i] - S[i] for i in known)
        dropped = sum(int(kn[x]["dropped"]) for x in T if x in kn)
        open_ = sum(int(kn[x]["open"]) for x in T if x in kn)
        gaps = (sum(s["gaps"]) +
                sum(int(kn[x]["gaps"]) for x in T if x in kn))
        stray = int(s["stray"]) + sum(int(kn[x]["stray"]) for x in T if x in kn)
        answered = sum(A[i] for i in known)
        wait = (sum(int(kn[x]["wait_mean"]) * int(kn[x]["responses"])
                    for x in T if x in kn) / answered) if answered else 0
        wait_max = max((int(kn[x]["wait_max"]) for x in T if x in kn),
                       default=0)
        queue = max((int(kn[x]["queue_max"]) for x in T if x in kn),
                    default=0)

        rows.append({
            "epoch": key[0], "pass": key[1], "slot": key[2],
            "route": q["route"], "offered": int(q["offered"]),
            "sent_s": int(q["sent"]) / window,
            "responses_s": int(s["total"]) / window,
            "loss_request": loss_req, "loss_response": loss_resp,
            "dropped": dropped, "open": open_, "gaps": gaps,
            "stray": stray, "wait_mean_us": wait,
            "wait_max_us": wait_max, "queue_max": queue,
            "backlog_ms": int(q["backlog_us"]) / 1000,
            "nodes_reported": len(known),
        })

    # ---------------- load curve ----------------

    for route in ("e-cube", "balanced"):
        g = [z for z in rows if z["route"] == route]
        if not g:
            continue
        limit, element = model(route)

        print(f"Routing {route}   (model: {limit:,.0f} transactions/s, "
              f"bottleneck {element})")
        print("-" * 78)
        print(f"{'offered':>9} {'sent':>9} {'responses':>10} "
              f"{'loss':>8} {'open':>6} {'wait':>8} {'w.max':>7} "
              f"{'queue':>5}  per s / us")

        levels = sorted({z["offered"] for z in g}, key=lambda a: a or 10**9)
        for a in levels:
            h = [z for z in g if z["offered"] == a]
            med = lambda k: statistics.median(z[k] for z in h)
            loss = sum(z["loss_request"] + z["loss_response"] +
                       z["dropped"] for z in h)
            print(f"{(str(a) if a else 'max'):>9} {med('sent_s'):>9.0f} "
                  f"{med('responses_s'):>10.0f} {loss:>8} "
                  f"{sum(z['open'] for z in h):>6} "
                  f"{med('wait_mean_us'):>8.1f} "
                  f"{max(z['wait_max_us'] for z in h):>7} "
                  f"{max(z['queue_max'] for z in h):>5}")

        peak = max(z["responses_s"] for z in g)
        print(f"  highest carried rate: {peak:,.0f} responses/s "
              f"= {100 * peak / limit:.0f} % of the model")
        print()

    # ---------------- nodes under full load ----------------

    for route in ("e-cube", "balanced"):
        keys_max = [k for k in keys if source[k]["route"] == route
                    and int(source[k]["offered"]) == 0]
        if not keys_max:
            continue
        print(f"Nodes under full load, {route}")
        print(f"  {'node':<7}{'req./s':>9}{'wait':>8}{'w.max':>8}"
              f"{'queue':>7}")
        for x in T:
            ns = [nodes[k][x] for k in keys_max if x in nodes.get(k, {})]
            if not ns:
                continue
            print(f"  {addr(x):<7}"
                  f"{statistics.median(int(n['requests']) for n in ns)/window:>9.0f}"
                  f"{statistics.median(int(n['wait_mean']) for n in ns):>8}"
                  f"{max(int(n['wait_max']) for n in ns):>8}"
                  f"{max(int(n['queue_max']) for n in ns):>7}")
        print()

    # ---------------- error events ----------------
    #
    # The clocks of all nodes run in sync. Whoever sees an error FIRST
    # in a slot sits closest to the cause; all later ones are knock-on
    # damage of the same disturbance.

    def targets_text(mask):
        """Bit mask of targets as text.

        Args:
            mask: Bit mask over the addresses.

        Returns:
            Addresses, comma separated.
        """
        return ",".join(addr(x) for x in range(16) if mask >> x & 1)

    events = []
    for key in keys:
        kn = nodes.get(key, {})
        t = []
        for x, n in kn.items():
            fe = int(n.get("first_error_us", -1))
            if fe >= 0:
                t.append((fe, addr(x), int(n.get("stray_targets", "0"), 16),
                          int(n["stray"]), int(n["gaps"])))
        fe = int(sink[key].get("first_error_us", -1))
        if fe >= 0:
            t.append((fe, "1111", int(sink[key].get("stray_targets", "0"), 16),
                      int(sink[key]["stray"]), sum(sink[key]["gaps"])))
        if t:
            events.append((key, sorted(t)))

    if events:
        print(f"Error events: {len(events)} of {len(keys)} slots")
        print("-" * 78)
        first_hit = {}
        for key, t in events:
            q = source[key]
            a = q["offered"] if q["offered"] != "0" else "max"
            ep = f"epoch {key[0]} " if key[0] else ""
            print(f"  {ep}pass {key[1]} slot {key[2]:>2} {q['route']:<12} "
                  f"offered {a}")
            for fe, k, mask, st, ga in t[:6]:
                fz = f" got requests for {targets_text(mask)}" if mask else ""
                print(f"     {fe/1000:8.3f} ms  {k}  stray={st:<6} "
                      f"gaps={ga:<6}{fz}")
            if len(t) > 6:
                print(f"     ... {len(t) - 6} more nodes")
            first_hit[t[0][1]] = first_hit.get(t[0][1], 0) + 1
        print("  Hit first: " + ", ".join(
            f"{k} ({n}x)" for k, n in sorted(first_hit.items(),
                                             key=lambda kv: -kv[1])))
        print()

    # ---------------- integrity ----------------

    v1 = sum(z["loss_request"] for z in rows)
    v2 = sum(z["loss_response"] for z in rows)
    vw = sum(z["dropped"] for z in rows)
    of = sum(z["open"] for z in rows)
    ga = sum(z["gaps"] for z in rows)
    st = sum(z["stray"] for z in rows)
    print("Bookkeeping over all slots")
    print(f"  requests lost on the way      {v1}")
    print(f"  responses lost on the way     {v2}")
    print(f"  queue overflowed              {vw}")
    print(f"  unanswered at end of slot     {of}")
    print(f"  sequence gaps                 {ga}")
    print(f"  misdelivered                  {st}")
    print()

    out = Path(directory) / "workload.csv"
    with out.open("w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    print(f"Complete table: {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
