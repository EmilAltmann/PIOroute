#!/usr/bin/env python3
"""Auswertung des Einzelpfad-Benchmarks.

Liest die mitgeschnittenen Konsolenausgaben aller Boards und setzt
daraus eine Messreihe ueber alle 152 gerichteten Pfade zusammen.

Die Pfadaufzaehlung steht hier ein zweites Mal -- absichtlich. Sie
ist die einzige Absprache zwischen sechzehn unabhaengig laufenden
Boards; eine unabhaengige Nachbildung faellt auf, wenn die
Firmware etwas anderes meint, als hier erwartet wird.
"""

import csv
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import SLOT_SEND_MS, adr, felder, versionstext  # noqa: E402

DIMS = 4
SINK = 0xF


# ------------------------------------------------------------
# Pfadaufzaehlung -- Spiegel von common/bench.h
# ------------------------------------------------------------

def free_dims(addr):
    """Freie Dimensionen einer Adresse, aufsteigend (wie bench_free_dims()).

    Args:
        addr: Adresse 0..15.

    Returns:
        Liste der Dimensionen, deren Bit 0 ist.
    """
    return [d for d in range(DIMS) if not (addr >> d) & 1]


def tuples(pool, k):
    """Geordnete k-Tupel in derselben Rangfolge wie bench_tuple().

    Args:
        pool: Auswahl (freie Dimensionen).
        k: Laenge der Tupel.

    Returns:
        Liste aller Tupel, Index = Rang.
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


def token_for(addr, dim):
    """Token-Index von addr in Dimension dim (wie token_for() in packet.h).

    Args:
        addr: Adresse vor der Kante.
        dim: Dimension der Kante.

    Returns:
        Token-Index, oder DIMS, wenn dim kein Ausgang ist.
    """
    index = 0
    for d in range(DIMS):
        if (addr >> d) & 1:
            continue
        if d == dim:
            return index
        index += 1
    return DIMS


def local_token(addr):
    """Token fuer lokale Zustellung an addr.

    Args:
        addr: Adresse.

    Returns:
        Anzahl der Ausgaenge.
    """
    return sum(1 for d in range(DIMS) if not (addr >> d) & 1)


def build_paths():
    """Alle 152 Pfade in der Reihenfolge von bench_path_at().

    Returns:
        Liste von Dicts mit start, target, hops, dims, nodes, tokens_used.
    """
    paths = []
    for a in range(16):
        pool = free_dims(a)
        for k in range(1, len(pool) + 1):
            for dims in tuples(pool, k):
                nodes = [a]
                addr = a
                for d in dims:
                    addr |= 1 << d
                    nodes.append(addr)
                used = k if addr == SINK else k + 1
                paths.append({
                    "start": a,
                    "target": addr,
                    "hops": k,
                    "dims": dims,
                    "nodes": nodes,
                    "tokens_used": used,
                })
    return paths


PATHS = build_paths()


def weg(p):
    """Pfad als Text.

    Args:
        p: Pfad aus PATHS.

    Returns:
        z.B. '0000>0010>0011'.
    """
    return ">".join(adr(n) for n in p["nodes"])


# ------------------------------------------------------------
# Logs lesen
# ------------------------------------------------------------

def parse(verzeichnis):
    """Protokolle eines Messverzeichnisses lesen, je Board ab dem letzten Neustart.

    Args:
        verzeichnis: Messverzeichnis mit <adresse>.log je Board.

    Returns:
        Tupel (mess, tx, stray, header, verworfen): BENCH-Zeilen je Slot,
        BENCHTX-Zeilen je Slot, Liste der BENCHSTRAY-Zeilen, je Board ob
        ab Neustart gelesen wurde, und Boards ohne Neustartmarke.
    """
    mess = {}          # slot -> liste von messungen
    tx = {}            # slot -> liste von senderberichten
    stray = []
    header = {}
    verworfen = []     # Boards ohne erkennbaren Neustart

    for datei in sorted(Path(verzeichnis).glob("*.log")):
        knoten = datei.stem
        zeilen_roh = datei.read_text(errors="replace").splitlines()

        # ------------------------------------------------------
        # Nur ab dem letzten Neustart auswerten
        # ------------------------------------------------------
        #
        # Vor dem Reset laufen die Uhren der Boards NICHT synchron
        # -- jedes ist zuletzt zu einem anderen Zeitpunkt
        # gestartet. Dieselbe Slotnummer meint auf zwei Boards
        # dann verschiedene Augenblicke, und genau daraus entsteht
        # der Eindruck, ein Knoten greife fremden Verkehr ab.
        #
        # Die Knoten melden sich nach dem Reset mit ihrem Banner;
        # die Quelle, die nicht mitresettet, schreibt eine eigene
        # Marke.
        letzter = -1
        for i, z in enumerate(zeilen_roh):
            if "Einzelpfad-Benchmark" in z:
                letzter = i
        zeilen_roh = zeilen_roh[letzter + 1:]
        header[knoten] = "ab Neustart" if letzter >= 0 else "ganz"
        if letzter < 0:
            verworfen.append(knoten)

        for zeile in zeilen_roh:
            zeile = zeile.strip()

            if zeile.startswith("BENCH "):
                f = felder(zeile)
                slot = int(f["slot"])
                mess.setdefault(slot, []).append({
                    "melder": knoten,
                    "durchlauf": int(f["durchlauf"]),
                    "empfangen": int(f["empfangen"]),
                    "gesendet": int(f["gesendet"]),
                    "luecken": int(f["luecken"]),
                    "erste": int(f.get("erste", -1)),
                    "weg": f.get("weg", ""),
                })
            elif zeile.startswith("BENCHTX "):
                f = felder(zeile)
                slot = int(f["slot"])
                tx.setdefault(slot, []).append({
                    "melder": knoten,
                    "durchlauf": int(f["durchlauf"]),
                    "gesendet": int(f["gesendet"]),
                    "stau": int(f["stau"]),
                    "takte": int(f["takte"]),
                })
            elif zeile.startswith("BENCHSTRAY "):
                f = felder(zeile)
                stray.append({
                    "melder": knoten,
                    "slot": int(f["slot"]),
                    "n": int(f["n"]),
                    "kennungen": int(f["kennungen"], 16),
                    "weg": f.get("weg", ""),
                })

    return mess, tx, stray, header, verworfen


# ------------------------------------------------------------
# Auswertung
# ------------------------------------------------------------

def kennungen_text(maske):
    """Bitmaske von Absenderkennungen als Text.

    Args:
        maske: Bitmaske ueber die Adressen.

    Returns:
        Adressen, kommagetrennt.
    """
    return ",".join(adr(m) for m in range(16) if maske >> m & 1)


def main():
    """Auswertung ausgeben und benchmark.csv schreiben.

    Returns:
        0 bei Erfolg, 1 ohne verwertbare Messungen.
    """
    if len(sys.argv) < 2:
        print("Aufruf: bench_auswertung.py <verzeichnis> [sendefenster_ms]")
        return 1

    verzeichnis = sys.argv[1]
    sende_ms = int(sys.argv[2]) if len(sys.argv) > 2 else SLOT_SEND_MS
    fenster = sende_ms / 1000.0

    mess, tx, stray, header, verworfen = parse(verzeichnis)

    print()
    print("=" * 72)
    print("Einzelpfad-Benchmark des gerichteten 4D-Hypercubes")
    print("=" * 72)
    print(f"{len(PATHS)} Pfade, Sendefenster {sende_ms} ms je Slot")
    print("\n".join(versionstext(verzeichnis)))
    print(f"{len(header)} Board(s) haben geliefert: "
          f"{', '.join(sorted(header))}")
    if verworfen:
        print(f"ohne Neustartmarke im Protokoll, ganz verwendet: "
              f"{', '.join(sorted(verworfen))}")
        print("  Unkritisch, solange 'bench lauf' den Vorlauf verworfen")
        print("  hat -- sonst koennten Zeilen von vor dem Reset drin")
        print("  stehen, deren Slotnummern zu einer anderen Uhr gehoeren.")
    print()

    zeilen = []
    fehlend = []
    kaputt = []

    for slot, p in enumerate(PATHS):
        eintraege = mess.get(slot, [])
        ziel = adr(p["target"])

        # Nur der ZIELknoten darf berichten -- alles andere waere ein
        # Fehler im Zeitplan, nicht in der Messung.
        eigene = [e for e in eintraege if e["melder"] == ziel]

        if not eigene:
            fehlend.append(slot)
            continue

        raten = [e["empfangen"] / fenster for e in eigene]
        verluste = [max(0, e["gesendet"] - e["empfangen"]) for e in eigene]
        luecken = sum(e["luecken"] for e in eigene)
        empfangen = sum(e["empfangen"] for e in eigene)

        txe = [t for t in tx.get(slot, []) if t["melder"] == adr(p["start"])]
        gesendet_sender = sum(t["gesendet"] for t in txe)
        stau = sum(t["stau"] for t in txe)
        takte = sum(t["takte"] for t in txe)

        z = {
            "slot": slot,
            "von": adr(p["start"]),
            "nach": ziel,
            "hops": p["hops"],
            "weg": weg(p),
            "messungen": len(eigene),
            "rate": statistics.median(raten),
            "rate_min": min(raten),
            "rate_max": max(raten),
            "empfangen": empfangen,
            "verlust": sum(verluste),
            "luecken": luecken,
            "erste_seq": max((e["erste"] for e in eigene), default=-1),
            "sender_gesendet": gesendet_sender,
            "stau_anteil": (stau / takte) if takte else 0.0,
        }
        zeilen.append(z)

        if z["rate"] == 0 or z["verlust"] or z["luecken"]:
            kaputt.append(z)

    # ---------------- Zusammenfassung ----------------

    gemessen = len(zeilen)
    sauber = gemessen - len(kaputt)

    print(f"gemessen {gemessen} von {len(PATHS)} Pfaden, "
          f"davon {sauber} ohne Verlust und ohne Luecke")

    if fehlend:
        ziele = sorted({adr(PATHS[s]['target']) for s in fehlend})
        print(f"ohne Messung: {len(fehlend)} Slots -- Zielknoten "
              f"{', '.join(ziele)} haben nichts gemeldet "
              f"(nicht am USB oder Ausgabe verloren)")
    print()

    if not zeilen:
        print("Keine verwertbaren Messungen.")
        return 1

    # ---------------- nach Hop-Zahl ----------------

    print("Durchsatz nach Pfadlaenge")
    print("-" * 72)
    print(f"{'hops':>4}  {'pfade':>6}  {'median':>10}  {'min':>10}  "
          f"{'max':>10}   Pakete/s")
    for h in range(1, 5):
        g = [z for z in zeilen if z["hops"] == h and z["rate"] > 0]
        if not g:
            continue
        r = [z["rate"] for z in g]
        print(f"{h:>4}  {len(g):>6}  {statistics.median(r):>10.0f}  "
              f"{min(r):>10.0f}  {max(r):>10.0f}")
    print()

    # ---------------- nach Art der Endpunkte ----------------
    #
    # Der aufschlussreichste Schnitt. Eine Transitstufe puffert das
    # Paket erst ganz ein und schiebt es dann ueber den internen
    # Link zum Router -- zweimal Speichern statt Durchreichen. Die
    # Senke tut das nicht, sie ist eine blanke Empfangs-SM. Was das
    # kostet, steht hier.

    print("Durchsatz nach Art der Endpunkte")
    print("-" * 72)
    print(f"{'von':<10}{'nach':<10}{'pfade':>6}  {'median':>10}  "
          f"{'min':>10}  {'max':>10}")
    for st, sf in (("Quelle", lambda z: z["von"] == "0000"),
                   ("Transit", lambda z: z["von"] != "0000")):
        for zt, zf in (("Senke", lambda z: z["nach"] == "1111"),
                       ("Transit", lambda z: z["nach"] != "1111")):
            g = [z for z in zeilen if sf(z) and zf(z) and z["rate"] > 0]
            if not g:
                continue
            r = [z["rate"] for z in g]
            print(f"{st:<10}{zt:<10}{len(g):>6}  "
                  f"{statistics.median(r):>10.0f}  {min(r):>10.0f}  "
                  f"{max(r):>10.0f}")
    print()

    # ---------------- Quelle -> Senke getrennt ----------------

    qs = [z for z in zeilen if z["von"] == "0000" and z["nach"] == "1111"]
    kk = [z for z in zeilen if not (z["von"] == "0000" and z["nach"] == "1111")]

    for name, gruppe in (("Quelle -> Senke (24 Wege)", qs),
                         ("Knoten zu Knoten", kk)):
        g = [z for z in gruppe if z["rate"] > 0]
        if not g:
            continue
        r = [z["rate"] for z in g]
        print(f"{name}: {len(g)} Pfade, Median {statistics.median(r):.0f} "
              f"Pakete/s, Spanne {min(r):.0f} bis {max(r):.0f}")
    print()

    # ---------------- Ausreisser ----------------

    schnell = sorted(zeilen, key=lambda z: -z["rate"])[:5]
    langsam = sorted([z for z in zeilen if z["rate"] > 0],
                     key=lambda z: z["rate"])[:5]

    print("Schnellste Pfade")
    for z in schnell:
        print(f"  {z['weg']:<26} {z['rate']:>9.0f} Pakete/s")
    print("Langsamste Pfade")
    for z in langsam:
        print(f"  {z['weg']:<26} {z['rate']:>9.0f} Pakete/s")
    print()

    # ---------------- Auffaelligkeiten ----------------

    if kaputt:
        print("Auffaellig")
        print("-" * 72)
        for z in kaputt:
            grund = []
            if z["rate"] == 0:
                grund.append("nichts angekommen")
            if z["verlust"]:
                grund.append(f"{z['verlust']} verloren")
            if z["luecken"]:
                grund.append(f"{z['luecken']} Luecken")
            if z["erste_seq"] > 0:
                grund.append(f"Anfang fehlt (erste Nr. {z['erste_seq']})")
            print(f"  Slot {z['slot']:>3}  {z['weg']:<26} "
                  f"{', '.join(grund)}  (Sender meldet "
                  f"{z['sender_gesendet']})")
        print()
    else:
        print("Kein Pfad mit Verlust, Luecke oder Ausfall.")
        print()

    if stray:
        print("Fremder Verkehr (ein Knoten bekam zugestellt, was nicht "
              "fuer ihn war)")
        print("-" * 72)
        for s in sorted(stray, key=lambda s: s["slot"])[:40]:
            print(f"  Slot {s['slot']:>3}  Knoten {s['melder']}  "
                  f"n={s['n']:<8} Kennungen {kennungen_text(s['kennungen'])}"
                  f"  (Weg {s['weg']})")
        if len(stray) > 40:
            print(f"  ... und {len(stray) - 40} weitere")
        print()
    else:
        print("Kein Knoten hat fremden Verkehr gesehen.")
        print()

    # ---------------- Engpass ----------------

    ohne_stau = [z for z in zeilen if z["rate"] > 0 and z["stau_anteil"] < 0.5
                 and z["sender_gesendet"]]
    if ohne_stau:
        print(f"WARNUNG: bei {len(ohne_stau)} Pfaden war die FIFO des "
              f"Senders meist leer -- dort begrenzt die CPU, nicht das "
              f"Netz.")
        print()

    # ---------------- CSV ----------------

    csv_datei = Path(verzeichnis) / "benchmark.csv"
    with csv_datei.open("w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(zeilen[0].keys()))
        w.writeheader()
        w.writerows(zeilen)
    print(f"Vollstaendige Tabelle: {csv_datei}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
