#!/usr/bin/env python3
"""Analysis of the node test.

Three views are matched per slot: what the source sent per stream
(NTTX), what the DUT received locally and injected itself (NTDUT) and
what arrived at the sink per stream (NTRX). Misdeliveries at nodes not
involved (NTSTRAY) show whether the DUT sends traffic in the wrong
direction.
"""

import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import SLOT_SEND_MS, fields, log_lines, version_text  # noqa: E402
KIND = {0: "local", 1: "forward", 2: "injected"}


def stream_name(i):
    """Readable name of a node test stream.

    Args:
        i: Stream number (nt_stream()).

    Returns:
        e.g. 'forward D0->D2'.
    """
    k, e, a = i >> 4, (i >> 2) & 3, i & 3
    if k == 0:
        return f"local   from D{e}"
    if k == 1:
        return f"forward D{e}->D{a}"
    return f"injected ->D{a}"


def read_reports(directory):
    """Read the NTTX, NTDUT, NTRX and NTSTRAY lines sorted by slot.

    Args:
        directory: Measurement directory.

    Returns:
        Tuple (tx, dut, rx, stray), each a dict (epoch, pass, slot) ->
        fields; stray holds lists.
    """
    tx, dut, rx, stray = {}, {}, {}, {}
    for _, epoch, z in log_lines(directory, ("NTTX ", "NTDUT ", "NTRX ", "NTSTRAY ")):
        r = fields(z)
        try:
            key = (epoch or 0, int(r["pass"]), int(r["slot"]))
            if z.startswith("NTTX "):
                r["s"] = {int(a): int(b) for a, b in
                          (x.split(":") for x in r.get("s", "").split(",") if x)}
                tx[key] = r
            elif z.startswith("NTDUT "):
                r["recv"] = {int(p[0]): [int(v) for v in p[1:]] for p in
                             (x.split(":") for x in r["received"].split(","))}
                r["inj"] = {int(a): int(b) for a, b in
                            (x.split(":") for x in r["injected"].split(","))}
                dut[key] = r
            elif z.startswith("NTRX "):
                r["s"] = {int(p[0]): [int(v) for v in p[1:]] for p in
                          (x.split(":") for x in r.get("s", "").split(",") if x)}
                rx[key] = r
            else:
                stray.setdefault(key, []).append(r)
        except (KeyError, ValueError, IndexError):
            continue    # truncated line
    return tx, dut, rx, stray


def main():
    """Print the analysis of the node test.

    Returns:
        0 on success, 1 without complete slots.
    """
    if len(sys.argv) < 2:
        print("Usage: analyze_nodetest.py <directory> [send_window_ms]")
        return 1
    directory = sys.argv[1]
    window = (int(sys.argv[2]) if len(sys.argv) > 2 else SLOT_SEND_MS) / 1000.0

    tx, dut, rx, stray = read_reports(directory)
    keys = sorted(set(tx) & set(dut) & set(rx))

    print()
    print("=" * 78)
    print("Node test")
    print("=" * 78)
    print(f"{len(keys)} complete slots (source, DUT and sink)")
    print("\n".join(version_text(directory)))
    incomplete = sorted(set(tx) - set(keys))
    if incomplete:
        print(f"{len(incomplete)} slots without all three reports skipped")
    print()
    if not keys:
        return 1

    rows = []
    for key in keys:
        q, d, s = tx[key], dut[key], rx[key]
        loss = gaps = 0
        late = 0
        local = forward = inj = 0
        per_input = {}
        for i, n in q["s"].items():
            k, e = i >> 4, (i >> 2) & 3
            per_input[e] = per_input.get(e, 0) + n
            if k == 0:
                got, ga, fi = d["recv"].get(e, [0, 0, -1])
                loss += n - got
                gaps += ga
                late += fi > 0
                local += got
            elif k == 1:
                got, ga, fi = s["s"].get(i, [0, 0, -1])
                loss += n - got
                gaps += ga
                late += fi > 0
                forward += got
        for a, n in d["inj"].items():
            if n:
                got, ga, fi = s["s"].get(32 | a, [0, 0, -1])
                loss += n - got
                gaps += ga
                inj += got
        stray_n = (int(d["stray"]) + int(s["stray"]) +
                   sum(int(r["n"]) for r in stray.get(key, [])))
        rows.append({
            "key": key, "dut": q["dut"], "inputs": q["inputs"],
            "local": int(q["local"]), "inject": int(q["inject"]),
            "throughput": (local + forward + inj) / window,
            "local_s": local / window, "forward_s": forward / window,
            "inj_s": inj / window,
            "input_s": {e: n / window for e, n in per_input.items()},
            "loss": loss, "gaps": gaps, "late": late,
            "stray": stray_n, "full": int(q["full"]),
            "error_us": int(d["first_error_us"]),
            "word": d["word"], "pc_error": d["pc_error"],
            "pc_end": d["pc_end"],
            "rx_error_us": int(s["first_error_us"]),
            "strays": stray.get(key, []),
        })

    for node in sorted({z["dut"] for z in rows}):
        g = [z for z in rows if z["dut"] == node]
        print(f"DUT {node}")
        print("-" * 78)
        print(f"{'inputs':>9} {'local':>5} {'inj':>5} | {'through.':>9} "
              f"{'local':>7} {'forward':>7} {'inj.':>7} | {'loss':>7} "
              f"{'gaps':>6} {'stray':>6} {'hit':>5}")
        configs = sorted({(z["inputs"].count("1"), z["inputs"], z["local"],
                           z["inject"]) for z in g})
        for _, m, lo, ei in configs:
            h = [z for z in g if z["inputs"] == m and z["local"] == lo
                 and z["inject"] == ei]
            med = lambda k: statistics.median(z[k] for z in h)
            hit = sum(1 for z in h if z["loss"] or z["gaps"] or z["stray"])
            print(f"{m:>9} {lo:>4}% {'on' if ei else 'off':>5} | "
                  f"{med('throughput'):>9.0f} {med('local_s'):>7.0f} "
                  f"{med('forward_s'):>7.0f} {med('inj_s'):>7.0f} | "
                  f"{sum(z['loss'] for z in h):>7} "
                  f"{sum(z['gaps'] for z in h):>6} "
                  f"{sum(z['stray'] for z in h):>6} {hit:>2}/{len(h):<2}")
        print("  throughput = everything that went through the DUT's router, "
              "per second")

        all_in = [z for z in g if z["inputs"] == node]
        if all_in and len(all_in[0]["input_s"]) > 1:
            print("  inflow per input with all inputs (median, packets/s): " +
                  ", ".join(f"D{e} {statistics.median(z['input_s'].get(e, 0) for z in all_in):.0f}"
                            for e in sorted(all_in[0]["input_s"])))
        print()

    disturbed = [z for z in rows if z["loss"] or z["gaps"] or z["stray"]]
    if disturbed:
        print(f"Disturbed slots: {len(disturbed)} of {len(rows)}")
        print("-" * 78)
        for z in disturbed[:30]:
            k = z["key"]
            ep = f"E{k[0]} " if k[0] else ""
            print(f"  {ep}P{k[1]} S{k[2]:>3} {z['dut']} inputs {z['inputs']} "
                  f"local {z['local']}% inject {'on' if z['inject'] else 'off'}: "
                  f"loss {z['loss']}, gaps {z['gaps']}, "
                  f"stray {z['stray']}")
            if z["error_us"] >= 0:
                print(f"      DUT:  first error {z['error_us']/1000:.3f} ms, "
                      f"word {z['word']}, PCs {z['pc_error']} / end {z['pc_end']}")
            if z["rx_error_us"] >= 0:
                print(f"      sink: first error {z['rx_error_us']/1000:.3f} ms")
            for r in z["strays"]:
                print(f"      stray at {r['node']}: n={r['n']} from "
                      f"{int(r['first_error_us'])/1000:.3f} ms, word {r['word']}")
        print()
    else:
        print("No disturbed slot: no loss, no gap, nothing misdelivered.")
        print()

    total = sum(z["throughput"] * window for z in rows)
    print(f"In total {total:,.0f} packets through the DUT, "
          f"loss {sum(z['loss'] for z in rows)}, "
          f"gaps {sum(z['gaps'] for z in rows)}, "
          f"stray {sum(z['stray'] for z in rows)}, "
          f"missed starts {sum(z['late'] for z in rows)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
