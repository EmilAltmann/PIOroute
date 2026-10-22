#!/usr/bin/env python3
"""Fehlerrate je Ziel und Weg aus einem oder mehreren Langzeitlaeufen.

    python3 tools/kante_auswertung.py <verzeichnis> [<verzeichnis> ...]

Fuer jedes Ziel: wie viele Anfragen hingingen, wie viele unterwegs
verloren gingen, in wie vielen Ereignissen (Slots), und ueber welchen
Weg die Anfragen liefen -- getrennt nach Routing. Damit laesst sich
ablesen, ob die Fehler an einer Kante haengen (dann wandern sie mit dem
Weg) oder am Zielknoten (dann bleiben sie beim Ziel).

Gezaehlt werden nur Slots, die langzeit.py vollstaendig ausgewertet hat
(slots.csv); Slots, die ein Reset angeschnitten hat, fallen heraus.
"""

import collections
import csv
import importlib.util
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import ROOT, adr, felder, protokoll, versionstext  # noqa: E402

T = list(range(1, 15))

spec = importlib.util.spec_from_file_location(
    "last", ROOT / "tools" / "last_auswertung.py")
last = importlib.util.module_from_spec(spec)
spec.loader.exec_module(last)


def weg(route, x):
    """Weg einer Anfrage 0000 -> x als Text.

    Args:
        route: 'e-cube' oder 'ausgeglichen'.
        x: Zielknoten.

    Returns:
        z.B. '0000>0100>1100'.
    """
    rq, _ = last.routen(route)
    return ">".join(adr(n) for n in last.pfad(0, rq[x]))


def lies(verz):
    """Ausgewertete Slots, Quellberichte und Knotenberichte der Fehlerslots.

    Gezaehlt werden nur Slots, die langzeit.py vollstaendig ausgewertet hat
    (slots.csv).

    Args:
        verz: Messverzeichnis eines Langzeitlaufs.

    Returns:
        Tupel (slots, tx, kn): Status je Slot, WLTX je Slot und WLNODE je
        Fehlerslot und Knoten.
    """
    verz = Path(verz)
    slots = {}
    for r in csv.DictReader(open(verz / "slots.csv")):
        if r["status"] in ("ok", "fehler"):
            slots[(r["epoche"], r["durchlauf"], r["slot"])] = r["status"]

    tx, kn = {}, collections.defaultdict(dict)
    for _, epoche, zeile in protokoll(verz, ("WLTX ", "WLNODE ")):
        f = felder(zeile)
        try:
            key = (str(epoche), f["durchlauf"], f["slot"])
        except KeyError:
            continue
        if key not in slots:
            continue
        if zeile.startswith("WLTX "):
            tx[key] = f
        elif slots[key] == "fehler":
            kn[key][f.get("knoten")] = f
    return slots, tx, kn


def main():
    """Fehlerrate je Ziel und Weg fuer alle genannten Verzeichnisse ausgeben.

    Returns:
        0, oder 1 ohne Verzeichnis.
    """
    if len(sys.argv) < 2:
        print(__doc__)
        return 1

    for verz in sys.argv[1:]:
        slots, tx, kn = lies(verz)
        anfragen = collections.defaultdict(lambda: [0] * 14)
        verloren = collections.defaultdict(lambda: [0] * 14)
        ereign = collections.defaultdict(lambda: [0] * 14)
        n_slots = collections.Counter()

        for key, f in tx.items():
            route = f["route"]
            n_slots[route] += 1
            q = [int(v) for v in f["ziele"].split(",")]
            for i in range(14):
                anfragen[route][i] += q[i]
            if slots[key] != "fehler":
                continue
            for i, x in enumerate(T):
                n = kn[key].get(adr(x))
                if n is None:
                    continue
                d = q[i] - int(n["anfragen"])
                if d > 0:
                    verloren[route][i] += d
                    ereign[route][i] += 1

        fehler = sum(1 for s in slots.values() if s == "fehler")
        print()
        print("=" * 78)
        print(f"{verz}")
        print(f"{len(slots)} Slots ausgewertet, {fehler} fehlerhaft")
        print("\n".join(versionstext(verz)))
        print("=" * 78)
        for route in sorted(anfragen):
            print(f"\nRouting {route}: {n_slots[route]} Slots")
            print(f"  {'Ziel':<6}{'Weg der Anfrage':<28}{'Anfragen':>14}"
                  f"{'Ereign.':>9}{'verloren':>10}{'je Paket':>11}")
            for i, x in enumerate(T):
                a = anfragen[route][i]
                if not a:
                    continue
                v = verloren[route][i]
                rate = f"{v / a:.1e}" if v else "-"
                obergrenze = "" if v else f"  (<{3 / a:.0e})"
                print(f"  {adr(x):<6}{weg(route, x):<28}{a:>14,}"
                      f"{ereign[route][i]:>9}{v:>10}{rate:>11}{obergrenze}")
        print("\n  je Paket = verlorene Anfragen / Anfragen. Ohne Verlust steht in")
        print("  Klammern die 95-%-Obergrenze nach der Dreierregel (3 / Anfragen).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
