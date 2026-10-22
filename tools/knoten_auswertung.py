#!/usr/bin/env python3
"""Auswertung des Knotentests.

Je Slot werden drei Sichten abgeglichen: was die Quelle je Strom
geschickt hat (NTTX), was der Pruefling lokal bekam und selbst
einspeiste (NTDUT) und was an der Senke je Strom ankam (NTRX).
Fremdzustellungen an unbeteiligten Knoten (NTSTRAY) zeigen, ob der
Pruefling Verkehr in die falsche Richtung schickt.
"""

import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import SLOT_SEND_MS, felder, protokoll, versionstext  # noqa: E402
ART = {0: "lokal", 1: "weiter", 2: "eingespeist"}


def stromname(i):
    """Lesbarer Name eines Knotentest-Stroms.

    Args:
        i: Strom-Nummer (nt_stream()).

    Returns:
        z.B. 'weiter D0->D2'.
    """
    k, e, a = i >> 4, (i >> 2) & 3, i & 3
    if k == 0:
        return f"lokal  von D{e}"
    if k == 1:
        return f"weiter D{e}->D{a}"
    return f"eingespeist ->D{a}"


def lies(verz):
    """NTTX-, NTDUT-, NTRX- und NTSTRAY-Zeilen nach Slot sortiert lesen.

    Args:
        verz: Messverzeichnis.

    Returns:
        Tupel (tx, dut, rx, stray), je Dict (epoche, durchlauf, slot) ->
        Felder; stray enthaelt Listen.
    """
    tx, dut, rx, stray = {}, {}, {}, {}
    for _, epoche, z in protokoll(verz, ("NTTX ", "NTDUT ", "NTRX ", "NTSTRAY ")):
        r = felder(z)
        try:
            key = (epoche or 0, int(r["durchlauf"]), int(r["slot"]))
            if z.startswith("NTTX "):
                r["s"] = {int(a): int(b) for a, b in
                          (x.split(":") for x in r.get("s", "").split(",") if x)}
                tx[key] = r
            elif z.startswith("NTDUT "):
                r["empf"] = {int(p[0]): [int(v) for v in p[1:]] for p in
                             (x.split(":") for x in r["empfangen"].split(","))}
                r["inj"] = {int(a): int(b) for a, b in
                            (x.split(":") for x in r["eingespeist"].split(","))}
                dut[key] = r
            elif z.startswith("NTRX "):
                r["s"] = {int(p[0]): [int(v) for v in p[1:]] for p in
                          (x.split(":") for x in r.get("s", "").split(",") if x)}
                rx[key] = r
            else:
                stray.setdefault(key, []).append(r)
        except (KeyError, ValueError, IndexError):
            continue    # angeschnittene Zeile
    return tx, dut, rx, stray


def main():
    """Auswertung des Knotentests ausgeben.

    Returns:
        0 bei Erfolg, 1 ohne vollstaendige Slots.
    """
    if len(sys.argv) < 2:
        print("Aufruf: knoten_auswertung.py <verzeichnis> [sendefenster_ms]")
        return 1
    verz = sys.argv[1]
    fenster = (int(sys.argv[2]) if len(sys.argv) > 2 else SLOT_SEND_MS) / 1000.0

    tx, dut, rx, stray = lies(verz)
    keys = sorted(set(tx) & set(dut) & set(rx))

    print()
    print("=" * 78)
    print("Knotentest")
    print("=" * 78)
    print(f"{len(keys)} vollstaendige Slots (Quelle, Pruefling und Senke)")
    print("\n".join(versionstext(verz)))
    unvollst = sorted(set(tx) - set(keys))
    if unvollst:
        print(f"{len(unvollst)} Slots ohne alle drei Berichte uebersprungen")
    print()
    if not keys:
        return 1

    zeilen = []
    for key in keys:
        q, d, s = tx[key], dut[key], rx[key]
        verlust = luecken = 0
        anfang = 0
        lokal = weiter = einsp = 0
        je_eingang = {}
        for i, n in q["s"].items():
            k, e = i >> 4, (i >> 2) & 3
            je_eingang[e] = je_eingang.get(e, 0) + n
            if k == 0:
                got, lu, fi = d["empf"].get(e, [0, 0, -1])
                verlust += n - got
                luecken += lu
                anfang += fi > 0
                lokal += got
            elif k == 1:
                got, lu, fi = s["s"].get(i, [0, 0, -1])
                verlust += n - got
                luecken += lu
                anfang += fi > 0
                weiter += got
        for a, n in d["inj"].items():
            if n:
                got, lu, fi = s["s"].get(32 | a, [0, 0, -1])
                verlust += n - got
                luecken += lu
                einsp += got
        fremd = (int(d["fremd"]) + int(s["fremd"]) +
                 sum(int(r["n"]) for r in stray.get(key, [])))
        zeilen.append({
            "key": key, "dut": q["dut"], "eingaenge": q["eingaenge"],
            "lokal": int(q["lokal"]), "einspeisen": int(q["einspeisen"]),
            "durchsatz": (lokal + weiter + einsp) / fenster,
            "lokal_s": lokal / fenster, "weiter_s": weiter / fenster,
            "einsp_s": einsp / fenster,
            "eingang_s": {e: n / fenster for e, n in je_eingang.items()},
            "verlust": verlust, "luecken": luecken, "anfang": anfang,
            "fremd": fremd, "stau": int(q["stau"]),
            "fehler_us": int(d["erster_fehler_us"]),
            "wort": d["wort"], "pc_fehler": d["pc_fehler"],
            "pc_ende": d["pc_ende"],
            "rx_fehler_us": int(s["erster_fehler_us"]),
            "strays": stray.get(key, []),
        })

    for knoten in sorted({z["dut"] for z in zeilen}):
        g = [z for z in zeilen if z["dut"] == knoten]
        print(f"Pruefling {knoten}")
        print("-" * 78)
        print(f"{'Eingaenge':>9} {'lokal':>5} {'einsp':>5} | {'Durchsatz':>9} "
              f"{'lokal':>7} {'weiter':>7} {'einsp.':>7} | {'Verlust':>7} "
              f"{'Lueck.':>6} {'fremd':>6} {'gest.':>5}")
        konf = sorted({(z["eingaenge"].count("1"), z["eingaenge"], z["lokal"],
                        z["einspeisen"]) for z in g})
        for _, m, lo, ei in konf:
            h = [z for z in g if z["eingaenge"] == m and z["lokal"] == lo
                 and z["einspeisen"] == ei]
            med = lambda k: statistics.median(z[k] for z in h)
            gest = sum(1 for z in h if z["verlust"] or z["luecken"] or z["fremd"])
            print(f"{m:>9} {lo:>4}% {'an' if ei else 'aus':>5} | "
                  f"{med('durchsatz'):>9.0f} {med('lokal_s'):>7.0f} "
                  f"{med('weiter_s'):>7.0f} {med('einsp_s'):>7.0f} | "
                  f"{sum(z['verlust'] for z in h):>7} "
                  f"{sum(z['luecken'] for z in h):>6} "
                  f"{sum(z['fremd'] for z in h):>6} {gest:>2}/{len(h):<2}")
        print("  Durchsatz = alles, was durch den Router des Pruefling ging, "
              "je Sekunde")

        alle = [z for z in g if z["eingaenge"] == knoten]
        if alle and len(alle[0]["eingang_s"]) > 1:
            print("  Zufluss je Eingang bei allen Eingaengen (Median, Pakete/s): " +
                  ", ".join(f"D{e} {statistics.median(z['eingang_s'].get(e, 0) for z in alle):.0f}"
                            for e in sorted(alle[0]["eingang_s"])))
        print()

    gestoert = [z for z in zeilen if z["verlust"] or z["luecken"] or z["fremd"]]
    if gestoert:
        print(f"Gestoerte Slots: {len(gestoert)} von {len(zeilen)}")
        print("-" * 78)
        for z in gestoert[:30]:
            k = z["key"]
            ep = f"E{k[0]} " if k[0] else ""
            print(f"  {ep}D{k[1]} S{k[2]:>3} {z['dut']} Eingaenge {z['eingaenge']} "
                  f"lokal {z['lokal']}% einsp {'an' if z['einspeisen'] else 'aus'}: "
                  f"Verlust {z['verlust']}, Luecken {z['luecken']}, "
                  f"fremd {z['fremd']}")
            if z["fehler_us"] >= 0:
                print(f"      Pruefling: erster Fehler {z['fehler_us']/1000:.3f} ms, "
                      f"Wort {z['wort']}, PCs {z['pc_fehler']} / Ende {z['pc_ende']}")
            if z["rx_fehler_us"] >= 0:
                print(f"      Senke:     erster Fehler {z['rx_fehler_us']/1000:.3f} ms")
            for r in z["strays"]:
                print(f"      fremd bei {r['knoten']}: n={r['n']} ab "
                      f"{int(r['erster_fehler_us'])/1000:.3f} ms, Wort {r['wort']}")
        print()
    else:
        print("Kein gestoerter Slot: kein Verlust, keine Luecke, nichts fremd "
              "zugestellt.")
        print()

    gesamt = sum(z["durchsatz"] * fenster for z in zeilen)
    print(f"Insgesamt {gesamt:,.0f} Pakete durch den Pruefling, "
          f"Verlust {sum(z['verlust'] for z in zeilen)}, "
          f"Luecken {sum(z['luecken'] for z in zeilen)}, "
          f"fremd {sum(z['fremd'] for z in zeilen)}, "
          f"verpasste Anfaenge {sum(z['anfang'] for z in zeilen)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
