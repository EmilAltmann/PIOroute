#!/usr/bin/env python3
"""Auswertung des Lastbetriebs (Anfrage -> Antwort).

Fuehrt drei Sichten je Slot zusammen -- Quelle (WLTX), jeden
Transitknoten (WLNODE) und die Senke (WLRX) -- und stellt die
getragene Last der angebotenen gegenueber, je Routingstrategie.

Die Routentabelle wird aus common/workload.h gelesen, nicht
kopiert: Das Modell rechnet damit genau das nach, was die
Firmware faehrt.
"""

import csv
import re
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import (ROOT, SLOT_SEND_MS, adr, felder, liste,  # noqa: E402
                     protokoll, versionstext)

T = list(range(1, 15))

# Kapazitaeten aus dem Einzelpfad-Benchmark (Pakete/s)
CAP_SRC = 78000       # Quelle -> Transit
CAP_IN = 75000        # Transit -> Transit (Eingangsstufe)
CAP_SINK = 145000     # Transit -> Senke
CAP_ROUTER = 145000   # interner Link eines Knotens



# ------------------------------------------------------------
# Routen und Modell
# ------------------------------------------------------------

def lies_tabelle(name):
    """Eine Routentabelle aus common/workload.h lesen.

    Args:
        name: Markierung im Kommentar, z.B. 'WL_TABELLE_ANFRAGE'.

    Returns:
        Dict Knoten -> Liste von vier Dimensionen.
    """
    text = (ROOT / "common" / "workload.h").read_text()
    block = text.split(name, 1)[1].split("};", 1)[0]
    tab = {}
    for m in re.finditer(r"\{\s*(\d),\s*(\d),\s*(\d),\s*(\d)\s*\},\s*"
                         r"/\*\s*([01]{4})", block):
        tab[int(m.group(5), 2)] = [int(m.group(i)) for i in range(1, 5)]
    return tab


def routen(strategie):
    """Routen aller Anfragen und Antworten einer Strategie.

    Args:
        strategie: 'e-cube' oder 'ausgeglichen'.

    Returns:
        Tupel (anfragen, antworten), je Dict Knoten -> Dimensionsfolge.
    """
    if strategie == "e-cube":
        rq = {x: [d for d in range(4) if x >> d & 1] for x in T}
        rs = {x: [d for d in range(4) if not x >> d & 1] for x in T}
    else:
        a, b = lies_tabelle("WL_TABELLE_ANFRAGE"), lies_tabelle("WL_TABELLE_ANTWORT")
        rq = {x: a[x][:bin(x).count("1")] for x in T}
        rs = {x: b[x][:4 - bin(x).count("1")] for x in T}
    return rq, rs


def pfad(a, dims):
    """Knotenfolge eines Wegs.

    Args:
        a: Startknoten.
        dims: Dimensionsfolge.

    Returns:
        Liste der Knoten vom Start bis zum Ziel.
    """
    p = [a]
    for d in dims:
        a |= 1 << d
        p.append(a)
    return p


def modell(strategie):
    """Hoechste tragbare Transaktionsrate und das begrenzende Glied.

    Rechnet mit den Kapazitaeten aus dem Einzelpfad-Benchmark
    (CAP_*) und gleichverteilten Zielen.

    Args:
        strategie: 'e-cube' oder 'ausgeglichen'.

    Returns:
        Tupel (rate, glied): Transaktionen/s und die Kante bzw. der Router,
        der zuerst voll ist.
    """
    rq, rs = routen(strategie)
    kante, router = {}, {}
    for x in T:
        for p in (pfad(0, rq[x]), pfad(x, rs[x])):
            for u, v in zip(p, p[1:]):
                kante[(u, v)] = kante.get((u, v), 0) + 1 / 14
            for n in p:
                if n not in (0, 15):
                    router[n] = router.get(n, 0) + 1 / 14
    grenzen = []
    for (u, v), last in kante.items():
        cap = CAP_SINK if v == 15 else (CAP_SRC if u == 0 else CAP_IN)
        grenzen.append((cap / last, f"Kante {adr(u)}>{adr(v)}"))
    for n, last in router.items():
        grenzen.append((CAP_ROUTER / last, f"Router {adr(n)}"))
    grenzen.sort()
    return grenzen[0]


# ------------------------------------------------------------
# Protokolle
# ------------------------------------------------------------


def lies(verzeichnis):
    """Slotberichte nach Slot sortiert lesen.

    Schluessel (epoche, durchlauf, slot); epoche ist 0, ausser bei
    Rohprotokollen von langzeit.py.

    Args:
        verzeichnis: Messverzeichnis.

    Returns:
        Tupel (quelle, knoten, senke): WLTX je Slot, WLNODE je Slot und
        Knoten, WLRX je Slot.
    """
    quelle, knoten, senke = {}, {}, {}
    for _, epoche, z in protokoll(verzeichnis, ("WLTX ", "WLNODE ", "WLRX ")):
        f = felder(z)
        try:
            key = (epoche or 0, int(f["durchlauf"]), int(f["slot"]))
            if z.startswith("WLTX "):
                f["ziele"] = liste(f["ziele"])
                quelle[key] = f
            elif z.startswith("WLNODE "):
                knoten.setdefault(key, {})[int(f["knoten"], 2)] = f
            else:
                for k in ("antworten", "luecken", "erste", "eingaenge"):
                    f[k] = liste(f[k])
                senke[key] = f
        except (KeyError, ValueError):
            continue    # angeschnittene Zeile beim Wiederverbinden
    return quelle, knoten, senke


def main():
    """Auswertung ausgeben und lastbetrieb.csv schreiben.

    Returns:
        0 bei Erfolg, 1 ohne verwertbare Slots.
    """
    if len(sys.argv) < 2:
        print("Aufruf: last_auswertung.py <verzeichnis> [sendefenster_ms]")
        return 1

    verz = sys.argv[1]
    fenster = (int(sys.argv[2]) if len(sys.argv) > 2 else SLOT_SEND_MS) / 1000.0

    quelle, knoten, senke = lies(verz)
    keys = sorted(set(quelle) & set(senke))

    print()
    print("=" * 78)
    print("Lastbetrieb: Anfrage (Quelle -> Knoten) -> Antwort (Knoten -> Senke)")
    print("=" * 78)
    print(f"{len(keys)} vollstaendige Slots (Quelle und Senke), "
          f"Sendefenster {fenster*1000:.0f} ms")
    print("\n".join(versionstext(verz)))

    fehlende_knoten = sorted({adr(x) for k in keys for x in T
                              if x not in knoten.get(k, {})})
    if fehlende_knoten:
        print(f"ohne Knotenbericht in mindestens einem Slot: "
              f"{', '.join(fehlende_knoten)}")
    print()

    if not keys:
        print("Keine verwertbaren Slots.")
        return 1

    zeilen = []
    for key in keys:
        q, s, kn = quelle[key], senke[key], knoten.get(key, {})
        Q = q["ziele"]                      # an Knoten 1..14 gesendet
        S = s["antworten"]                  # von Knoten 1..14 erhalten
        R = [int(kn[x]["anfragen"]) if x in kn else None for x in T]
        A = [int(kn[x]["antworten"]) if x in kn else None for x in T]

        bekannt = [i for i in range(14) if R[i] is not None]
        v_anfrage = sum(Q[i] - R[i] for i in bekannt)
        v_antwort = sum(A[i] - S[i] for i in bekannt)
        verworfen = sum(int(kn[x]["verworfen"]) for x in T if x in kn)
        offen = sum(int(kn[x]["offen"]) for x in T if x in kn)
        luecken = (sum(s["luecken"]) +
                   sum(int(kn[x]["luecken"]) for x in T if x in kn))
        fremd = int(s["fremd"]) + sum(int(kn[x]["fremd"]) for x in T if x in kn)
        beantw = sum(A[i] for i in bekannt)
        warte = (sum(int(kn[x]["warte_mittel"]) * int(kn[x]["antworten"])
                     for x in T if x in kn) / beantw) if beantw else 0
        warte_max = max((int(kn[x]["warte_max"]) for x in T if x in kn),
                        default=0)
        schlange = max((int(kn[x]["schlange_max"]) for x in T if x in kn),
                       default=0)

        zeilen.append({
            "epoche": key[0], "durchlauf": key[1], "slot": key[2],
            "route": q["route"], "angebot": int(q["angebot"]),
            "gesendet_s": int(q["gesendet"]) / fenster,
            "antworten_s": int(s["summe"]) / fenster,
            "verlust_anfrage": v_anfrage, "verlust_antwort": v_antwort,
            "verworfen": verworfen, "offen": offen, "luecken": luecken,
            "fremd": fremd, "warte_mittel_us": warte,
            "warte_max_us": warte_max, "schlange_max": schlange,
            "rueckstand_ms": int(q["rueckstand_us"]) / 1000,
            "knoten_gemeldet": len(bekannt),
        })

    # ---------------- Lastkurve ----------------

    for route in ("e-cube", "ausgeglichen"):
        g = [z for z in zeilen if z["route"] == route]
        if not g:
            continue
        grenze, glied = modell(route)

        print(f"Routing {route}   (Modell: {grenze:,.0f} Transaktionen/s, "
              f"Engpass {glied})")
        print("-" * 78)
        print(f"{'Angebot':>9} {'gesendet':>9} {'Antworten':>10} "
              f"{'Verlust':>8} {'offen':>6} {'warte':>8} {'w.max':>7} "
              f"{'Schl.':>5}  je s / us")

        stufen = sorted({z["angebot"] for z in g}, key=lambda a: a or 10**9)
        for a in stufen:
            h = [z for z in g if z["angebot"] == a]
            med = lambda k: statistics.median(z[k] for z in h)
            verlust = sum(z["verlust_anfrage"] + z["verlust_antwort"] +
                          z["verworfen"] for z in h)
            print(f"{(str(a) if a else 'max'):>9} {med('gesendet_s'):>9.0f} "
                  f"{med('antworten_s'):>10.0f} {verlust:>8} "
                  f"{sum(z['offen'] for z in h):>6} "
                  f"{med('warte_mittel_us'):>8.1f} "
                  f"{max(z['warte_max_us'] for z in h):>7} "
                  f"{max(z['schlange_max'] for z in h):>5}")

        spitze = max(z["antworten_s"] for z in g)
        print(f"  hoechste getragene Rate: {spitze:,.0f} Antworten/s "
              f"= {100 * spitze / grenze:.0f} % des Modells")
        print()

    # ---------------- Knoten unter Volllast ----------------

    for route in ("e-cube", "ausgeglichen"):
        keys_max = [k for k in keys if quelle[k]["route"] == route
                    and int(quelle[k]["angebot"]) == 0]
        if not keys_max:
            continue
        print(f"Knoten unter Volllast, {route}")
        print(f"  {'Knoten':<7}{'Anfr./s':>9}{'warte':>8}{'w.max':>8}"
              f"{'Schl.':>7}")
        for x in T:
            ns = [knoten[k][x] for k in keys_max if x in knoten.get(k, {})]
            if not ns:
                continue
            print(f"  {adr(x):<7}"
                  f"{statistics.median(int(n['anfragen']) for n in ns)/fenster:>9.0f}"
                  f"{statistics.median(int(n['warte_mittel']) for n in ns):>8}"
                  f"{max(int(n['warte_max']) for n in ns):>8}"
                  f"{max(int(n['schlange_max']) for n in ns):>7}")
        print()

    # ---------------- Fehlerereignisse ----------------
    #
    # Die Uhren aller Knoten laufen synchron. Wer in einem Slot als
    # ERSTER einen Fehler sieht, sitzt am naechsten an der Ursache;
    # alle spaeteren sind Folgeschaeden derselben Stoerung.

    def ziele(maske):
        """Bitmaske von Zielen als Text.

        Args:
            maske: Bitmaske ueber die Adressen.

        Returns:
            Adressen, kommagetrennt.
        """
        return ",".join(adr(x) for x in range(16) if maske >> x & 1)

    ereignisse = []
    for key in keys:
        kn = knoten.get(key, {})
        t = []
        for x, n in kn.items():
            fe = int(n.get("erster_fehler_us", -1))
            if fe >= 0:
                t.append((fe, adr(x), int(n.get("fremde_ziele", "0"), 16),
                          int(n["fremd"]), int(n["luecken"])))
        fe = int(senke[key].get("erster_fehler_us", -1))
        if fe >= 0:
            t.append((fe, "1111", int(senke[key].get("fremde_ziele", "0"), 16),
                      int(senke[key]["fremd"]), sum(senke[key]["luecken"])))
        if t:
            ereignisse.append((key, sorted(t)))

    if ereignisse:
        print(f"Fehlerereignisse: {len(ereignisse)} von {len(keys)} Slots")
        print("-" * 78)
        erster = {}
        for key, t in ereignisse:
            q = quelle[key]
            a = q["angebot"] if q["angebot"] != "0" else "max"
            ep = f"Epoche {key[0]} " if key[0] else ""
            print(f"  {ep}Durchlauf {key[1]} Slot {key[2]:>2} {q['route']:<12} "
                  f"Angebot {a}")
            for fe, k, maske, fr, lu in t[:6]:
                fz = f" bekam Anfragen fuer {ziele(maske)}" if maske else ""
                print(f"     {fe/1000:8.3f} ms  {k}  fremd={fr:<6} "
                      f"luecken={lu:<6}{fz}")
            if len(t) > 6:
                print(f"     ... {len(t) - 6} weitere Knoten")
            erster[t[0][1]] = erster.get(t[0][1], 0) + 1
        print("  Zuerst betroffen: " + ", ".join(
            f"{k} ({n}x)" for k, n in sorted(erster.items(),
                                             key=lambda kv: -kv[1])))
        print()

    # ---------------- Integritaet ----------------

    v1 = sum(z["verlust_anfrage"] for z in zeilen)
    v2 = sum(z["verlust_antwort"] for z in zeilen)
    vw = sum(z["verworfen"] for z in zeilen)
    of = sum(z["offen"] for z in zeilen)
    lu = sum(z["luecken"] for z in zeilen)
    fr = sum(z["fremd"] for z in zeilen)
    print("Buchfuehrung ueber alle Slots")
    print(f"  Anfragen unterwegs verloren   {v1}")
    print(f"  Antworten unterwegs verloren  {v2}")
    print(f"  Warteschlange uebergelaufen   {vw}")
    print(f"  bei Slotende unbeantwortet    {of}")
    print(f"  Folgeluecken                  {lu}")
    print(f"  fremd zugestellt              {fr}")
    print()

    out = Path(verz) / "lastbetrieb.csv"
    with out.open("w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(zeilen[0].keys()))
        w.writeheader()
        w.writerows(zeilen)
    print(f"Vollstaendige Tabelle: {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
