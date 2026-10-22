#!/usr/bin/env python3
"""Langzeittest im Lastbetrieb -- zum Laufenlassen ueber Nacht.

    python3 tools/langzeit.py [--stunden H] [--fehler-reset N]
                              [--max-epoche MIN] [--max-versatz-ms MS]
                              [--ziele MASKE] [--route R] [--flashen]
                              [--verz VERZEICHNIS]

Voraussetzung: Alle 16 Boards tragen die Lastbetrieb-Firmware
(-DCUBE_WORKLOAD=ON). --flashen baut sie und flasht alle Boards
vorher.

Was das Programm tut
--------------------

* Es liest alle 16 Boards mit, gebunden ueber die Seriennummer aus
  tools/boards.map, und verbindet sich nach jedem Reset neu.

* Es setzt den Wuerfel zurueck und laesst danach den Lastbetrieb
  endlos laufen: 24 Slots je Durchlauf, alle Laststufen, beide
  Routings, zufaellige Bearbeitungszeit 0..100 us je Knoten.

* Jeder Slot wird sofort ausgewertet: Quelle (WLTX), 14 Knoten
  (WLNODE) und Senke (WLRX) werden gegeneinander abgeglichen.

* Es setzt den Wuerfel selbsttaetig zurueck, wenn
    - N Slots in Folge fehlerhaft waren (--fehler-reset, Std. 2;
      ein einzelner Fehler wird vom Neuaufsetzen am Slotanfang
      ohnehin bereinigt -- ob das klappt, ist selbst ein Befund),
    - ein Knoten sechs Slots lang keinen Bericht liefert (liefert ein
      Anschluss 5 s lang gar nichts, wird er vorher neu verbunden),
    - die Quelle schweigt,
    - ein Board unerwartet neu startet oder vom USB verschwindet,
    - die Uhren auseinanderlaufen (--max-versatz-ms). Gemessen wird
      die Spanne der Ankunftszeiten der Slotberichte am PC ueber alle
      16 Boards. Sie muss unter dem START-Fenster von 100 ms bleiben,
      sonst setzt ein Empfaenger neu auf, waehrend schon gesendet
      wird. Schon direkt nach dem Reset liegen die Knoten rund 33 ms
      hinter der Quelle (ihre Uhr beginnt erst nach dem Hochfahren),
      fuer Drift bleiben also etwa 40 ms Reserve.
    - eine Epoche --max-epoche Minuten alt ist (Vorsorge gegen Drift).

* Es pflegt im Messverzeichnis:
    bericht.md       ALLES auf einen Blick, nach jedem Slot neu
                     geschrieben: Gesamtbilanz, Laststufen, Knoten,
                     Uhrdrift, Resets, Fehlerslots, Ereignisse
    ereignisse.log   fortlaufendes Protokoll aller Ereignisse
    slots.csv        eine Zeile je Slot
    roh/XXXX.log     Rohzeilen jedes Boards mit Epoche und Uhrzeit

Beenden mit Strg+C -- der Bericht wird dann abgeschlossen.
Ueber Nacht am besten mit verhindertem Ruhezustand starten:

    systemd-inhibit --what=sleep:idle python3 tools/langzeit.py
"""

import argparse
import collections
import csv
import glob
import os
import selectors
import signal
import statistics
import subprocess
import sys
import termios
import time
import tty
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import firmware  # noqa: E402
from cubelog import (ROOT, QUELLE, SENKE, SLOT_MS, SLOT_SEND_MS,  # noqa: E402
                     SLOT_EPOCH_MS, adr, felder, kennung, konst, liste,
                     seriennummern)

T = list(range(1, 15))

SLOT_S = SLOT_MS / 1000
FENSTER_S = SLOT_SEND_MS / 1000
EPOCH_S = SLOT_EPOCH_MS / 1000
SLOTS = konst("workload.h", "WL_LEVELS") * konst("workload.h", "WL_STRATEGIES")

# Nach einem Reset melden sich 15 Boards neu an. In diesem Fenster
# sind Abmeldungen und Startmeldungen erwartet.
ERWARTET_S = EPOCH_S + 4
# So lange werden nach einem Reset keine Slotberichte angenommen.
IGNORIER_S = 3.0
# Spaetestens dann gilt ein Slot als abgeschlossen, auch wenn Berichte fehlen.
SLOT_FRIST_S = 1.5

FEHLERARTEN = [
    ("anfragen_verloren", "Anfragen unterwegs verloren"),
    ("antworten_verloren", "Antworten unterwegs verloren"),
    ("verworfen", "Warteschlange uebergelaufen"),
    ("offen", "bei Slotende unbeantwortet"),
    ("luecken", "Folgeluecken"),
    ("fremd", "fremd zugestellt"),
    ("anfang_verpasst", "Slotanfang verpasst"),
]

RESETARTEN = {
    "start": "Start",
    "planmaessig": "planmaessig (Epoche abgelaufen)",
    "fehler": "Fehlerslots in Folge",
    "knoten_fehlt": "Knoten meldet nicht",
    "quelle_still": "Quelle meldet nicht",
    "uhrversatz": "Uhrversatz zu gross",
    "usb_getrennt": "Board vom USB getrennt",
    "neustart_unerwartet": "Board unerwartet neu gestartet",
    "quelle_neustart": "Quelle neu gestartet",
}


def jetzt():
    """Aktuelle Uhrzeit fuer Protokoll und Bericht.

    Returns:
        Text 'JJJJ-MM-TT hh:mm:ss'.
    """
    return datetime.now().strftime("%Y-%m-%d %H:%M:%S")


def dauer(s):
    """Sekunden als lesbare Dauer.

    Args:
        s: Dauer in Sekunden.

    Returns:
        Text wie '7 h 12 min' oder '3 min 05 s'.
    """
    s = int(s)
    return f"{s // 3600} h {s % 3600 // 60:02d} min" if s >= 3600 else \
        f"{s // 60} min {s % 60:02d} s"


# ------------------------------------------------------------
# Ein Board
# ------------------------------------------------------------

class Board:
    """Ein Board: USB-Konsole, Rohprotokoll und Zustand fuer die Waechter."""
    def __init__(self, addr, ser, rohverz):
        """Board anlegen; die Konsole wird erst mit oeffnen() geoeffnet.

        Args:
            addr: Adresse wie '0110'.
            ser: Flash-Seriennummer.
            rohverz: Verzeichnis fuer das Rohprotokoll <addr>.log.
        """
        self.addr, self.ser = addr, ser
        self.fd = None
        self.buf = b""
        self.letzte_daten = 0.0
        self.geoeffnet = 0.0
        self.roh = open(rohverz / f"{addr}.log", "a", buffering=1)
        self.fehlt_in_folge = 0
        self.fehl_resets = 0
        self.ausgefallen = False
        self.versatz = None          # s, Slotbericht relativ zur Quelle
        self.drift = []              # (t_quelle, versatz) dieser Epoche
        self.ppm = None
        self.ppm_alle = []

    def pfad(self):
        """Geraetelink der Konsole.

        Returns:
            Pfad unter /dev/serial/by-id/, oder None, wenn das Board nicht am
            USB haengt.
        """
        g = glob.glob(f"/dev/serial/by-id/*_{self.ser}-if00")
        return g[0] if g else None

    def oeffnen(self):
        """Konsole oeffnen und roh schalten.

        Returns:
            True, wenn die Konsole offen ist.
        """
        p = self.pfad()
        if not p:
            return False
        try:
            fd = os.open(p, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError:
            return False
        try:
            # Sofort roh schalten und alles Gepufferte verwerfen: Im
            # Normalmodus wuerde der PC empfangene Zeichen zuruecksenden.
            # Die Knoten lesen ihre Konsole nicht -- das Echo bliebe im
            # Ausgabepuffer haengen und liesse das naechste close() bzw.
            # open() sekundenlang blockieren (bei 0011 beobachtet).
            tty.setraw(fd, termios.TCSANOW)
            termios.tcflush(fd, termios.TCIOFLUSH)
        except (termios.error, OSError):
            os.close(fd)
            return False
        self.fd, self.buf = fd, b""
        self.letzte_daten = time.monotonic()
        self.geoeffnet = time.monotonic()
        return True

    def schliessen(self):
        """Konsole schliessen; ungesendete Ausgabe wird verworfen."""
        if self.fd is not None:
            try:
                termios.tcflush(self.fd, termios.TCOFLUSH)
            except (termios.error, OSError):
                pass
            try:
                os.close(self.fd)
            except OSError:
                pass
        self.fd = None

    def senden(self, daten):
        """Bytes an das Board senden (z.B. 'r' an die Quelle).

        Args:
            daten: Bytes.

        Returns:
            True, wenn sie geschrieben wurden.
        """
        if self.fd is None:
            return False
        try:
            os.write(self.fd, daten)
            return True
        except OSError:
            return False


# ------------------------------------------------------------
# Der Langzeittest
# ------------------------------------------------------------

class Langzeit:
    """Der Langzeittest: liest alle Boards, wertet Slots aus, setzt zurueck."""
    def __init__(self, args):
        """Messverzeichnis, Boards und Bilanz anlegen.

        Args:
            args: Kommandozeilenargumente (argparse.Namespace).
        """
        self.args = args
        self.verz = Path(args.verz)
        (self.verz / "roh").mkdir(parents=True, exist_ok=True)

        self.boards = {a: Board(a, ser, self.verz / "roh")
                       for a, ser in seriennummern().items()}
        if QUELLE not in self.boards or SENKE not in self.boards:
            sys.exit("boards.map ohne Quelle oder Senke")

        self.sel = selectors.DefaultSelector()
        self.laeuft = True
        self.ende_grund = ""
        self.start_wall = jetzt()
        self.start = time.monotonic()

        # Epochen: Abschnitt zwischen zwei Resets.
        self.epoche = 0
        self.reset_zeit = -1e9
        self.warte_auf_start = False
        self.epoche_start = None
        self.letzter_wltx = None
        self.quelle_reboots = 0
        self.r_nachholen = None      # Zeitpunkt, an dem 'r' nachgeschickt wird
        self.quelle_war_weg = False
        self.wltx_je_gesehen = False
        self.still_resets_ohne_wltx = 0
        self.epochen = []            # Zusammenfassung je Epoche
        self.ep = None

        self.pending = {}
        self.fertig = set()          # abgeschlossene Slots dieser Epoche
        self.fehler_in_folge = 0
        self.config = {}
        self.versionen = {}          # Adresse -> Firmware-Kennung (VERSION)
        self.versionen_gemeldet = False

        # Bilanz
        self.n_slots = self.n_ok = self.n_fehler = self.n_unvollst = 0
        self.n_selbstheilung = 0
        self.vorher_fehler = False
        self.transaktionen = 0
        self.anfragen = 0
        self.fehler = collections.Counter()
        self.resets = collections.Counter()
        self.reset_liste = collections.deque(maxlen=30)
        self.max_warte = self.max_schlange = self.max_rueckstand = 0
        self.spanne = None
        self.max_spanne = 0.0
        self.stufen = collections.defaultdict(list)       # (route, angebot) -> [Antworten/s]
        self.stufen_fehler = collections.Counter()
        self.knoten = {adr(x): collections.Counter() for x in T + [15]}
        self.knoten_warte = collections.Counter()
        self.knoten_schlange = collections.Counter()
        self.fehlerslots = collections.deque(maxlen=20)
        self.ereignisse = collections.deque(maxlen=40)
        self.letzter_bericht = 0

        self.ereignislog = open(self.verz / "ereignisse.log", "a", buffering=1)
        self.csvdatei = open(self.verz / "slots.csv", "a", newline="")
        self.csv = csv.writer(self.csvdatei)
        if self.csvdatei.tell() == 0:
            self.csv.writerow(
                ["zeit", "epoche", "durchlauf", "slot", "route", "angebot",
                 "status", "gesendet", "antworten", "antworten_s"]
                + [k for k, _ in FEHLERARTEN]
                + ["warte_max_us", "schlange_max", "rueckstand_us",
                   "versatz_spanne_ms", "fehlende", "erster_fehler"])

    # ---------------- Ereignisse ----------------

    def ereignis(self, text):
        """Ein Ereignis protokollieren: ereignisse.log, Bericht und Konsole.

        Args:
            text: Beschreibung.
        """
        z = f"{jetzt()}  [Epoche {self.epoche}]  {text}"
        self.ereignislog.write(z + "\n")
        self.ereignisse.append(z)
        print(z, flush=True)

    # ---------------- Geraete ----------------

    def geraete_pruefen(self):
        """Nicht verbundene Boards oeffnen, sobald sie am USB auftauchen.

        Kommt die Quelle nach einer Trennung zurueck, wird ein Reset
        nachgeholt -- ob sie neu gestartet ist, ist unbekannt.
        """
        for b in self.boards.values():
            if b.fd is None and b.oeffnen():
                self.sel.register(b.fd, selectors.EVENT_READ, b)
                if b.addr == QUELLE and self.quelle_war_weg:
                    # Die Quelle war weg. Ob sie neu gestartet ist,
                    # wissen wir nicht -- ein Reset schafft Klarheit.
                    self.quelle_war_weg = False
                    self.r_nachholen = time.monotonic() + 3

    def verloren(self, b):
        """Ein Board ist vom USB verschwunden.

        Ausserhalb des erwarteten Fensters nach einem Reset loest das einen
        Wuerfel-Reset aus.

        Args:
            b: Das Board.
        """
        self.sel.unregister(b.fd)
        b.schliessen()
        seit_reset = time.monotonic() - self.reset_zeit
        if b.addr == QUELLE:
            self.quelle_war_weg = True
            self.ereignis("Quelle vom USB getrennt")
            return
        if seit_reset > ERWARTET_S:
            self.ereignis(f"Knoten {b.addr} vom USB getrennt")
            self.reset(f"Knoten {b.addr} vom USB getrennt", "usb_getrennt")

    def lesen(self, b, t):
        """Verfuegbare Daten eines Boards lesen und in Zeilen zerlegen.

        Args:
            b: Das Board.
            t: Ankunftszeit (time.monotonic()) fuer alle gelesenen Zeilen.
        """
        try:
            daten = os.read(b.fd, 65536)
        except BlockingIOError:
            return
        except OSError:
            daten = b""
        if not daten:
            self.verloren(b)
            return
        b.letzte_daten = t
        b.buf += daten
        *zeilen, b.buf = b.buf.split(b"\n")
        for roh in zeilen:
            z = roh.decode(errors="replace").strip()
            if z:
                b.roh.write(f"E{self.epoche} {jetzt()} {z}\n")
                self.zeile(b, z, t)

    # ---------------- Zeilen ----------------

    def zeile(self, b, z, t):
        """Eine Protokollzeile verarbeiten.

        Erkennt Neustartmarken und Startmeldungen, prueft die Firmware gegen
        --ziele und --route und sortiert Slotberichte nach Slot ein.

        Args:
            b: Das Board, von dem die Zeile kam.
            z: Die Zeile.
            t: Ankunftszeit.
        """
        seit_reset = t - self.reset_zeit

        if z.startswith("VERSION "):
            self.version(b, felder(z))
            return

        if z.startswith(("=== Einzelpfad", "=== Knotentest", "BENCH", "NT")):
            self.beenden("Board {} laeuft nicht im Lastbetrieb ({}). "
                         "Mit --flashen neu starten.".format(b.addr, z[:40]))
            return

        if b.addr == QUELLE and z.startswith("=== Lastbetrieb neu gestartet"):
            if self.warte_auf_start:
                self.epoche_bestaetigt(t)
            else:
                self.neue_epoche("Quelle hat selbst neu gestartet", "quelle_neustart", t)
                self.epoche_bestaetigt(t)
            return

        if z.startswith("PIO cube "):
            # Kurz nach dem Oeffnen des Anschlusses ist eine Startmeldung
            # kein Absturz: Sie stammt vom letzten Reset und kam nur spaet
            # an, weil der Anschluss belegt war (beobachtet bei 0010,
            # 13 s nach dem Reset). Ein echter Absturz faellt vorher auf,
            # weil das Board dabei vom USB verschwindet (verloren()).
            if t - b.geoeffnet < 3.0:
                return
            if seit_reset > ERWARTET_S:
                if b.addr == QUELLE:
                    self.ereignis("Quelle unerwartet neu gestartet")
                    self.neue_epoche("Quelle unerwartet neu gestartet",
                                     "quelle_neustart", t)
                else:
                    self.reset(f"Knoten {b.addr} unerwartet neu gestartet",
                               "neustart_unerwartet")
            return

        if not z.startswith(("WLTX ", "WLNODE ", "WLRX ")):
            return

        f = felder(z)
        try:
            key = (self.epoche, int(f["durchlauf"]), int(f["slot"]))
        except (KeyError, ValueError):
            return

        if z.startswith("WLTX "):
            wer = QUELLE
            if self.warte_auf_start and key[1] == 0 and key[2] <= 1 and \
                    seit_reset > IGNORIER_S:
                # Startmeldung verpasst, aber die Quelle zaehlt frisch.
                self.epoche_bestaetigt(t)
            self.letzter_wltx = t
            self.wltx_je_gesehen = True
            self.still_resets_ohne_wltx = 0
            if not self.config:
                self.config = {"rot": f.get("rot"), "ziele": f.get("ziele_maske")}
                soll = int(self.args.ziele, 16)
                if int(f.get("ziele_maske", "0"), 16) != soll:
                    self.beenden(f"Firmware hat Ziele {f.get('ziele_maske')}, "
                                 f"erwartet {soll:04x} -- mit --flashen neu starten")
                    return
            if self.args.route != "beide" and f.get("route") != self.args.route:
                self.beenden(f"Firmware faehrt Routing {f.get('route')}, erwartet "
                             f"{self.args.route} -- mit --flashen neu starten")
                return
        elif z.startswith("WLRX "):
            wer = SENKE
        else:
            wer = f.get("knoten", "?")

        if wer != b.addr:
            self.ereignis(f"Board {b.addr} meldet sich als {wer} -- "
                          f"falsche Firmware?")
            return

        if self.warte_auf_start or seit_reset < IGNORIER_S:
            return
        if key in self.fertig:
            return      # Nachzuegler zu einem schon ausgewerteten Slot

        e = self.pending.setdefault(key, {"t0": t, "teile": {}})
        e["teile"][wer] = (f, t)

    # ---------------- Resets ----------------

    def version(self, b, f):
        """Firmware-Kennung eines Boards vermerken und vergleichen.

        Meldet ein Board eine andere Kennung als die uebrigen, wird das
        als Ereignis protokolliert.

        Args:
            b: Das Board.
            f: Felder der VERSION-Zeile.
        """
        neu = kennung(f)
        alt = self.versionen.get(b.addr)
        self.versionen[b.addr] = neu
        andere = {k for a, k in self.versionen.items() if a != b.addr}
        if alt is None and not self.versionen_gemeldet:
            self.versionen_gemeldet = True
            self.ereignis(f"Firmware: {neu}")
        if andere and neu not in andere:
            self.ereignis(f"WARNUNG: Board {b.addr} traegt andere Firmware: {neu}")
        elif alt is not None and alt != neu:
            self.ereignis(f"Board {b.addr} meldet neue Firmware: {neu}")

    def neue_epoche(self, grund, art, t):
        """Eine neue Epoche beginnen: Buchfuehrung zuruecksetzen, Reset vermerken.

        Args:
            grund: Text fuer Protokoll und Bericht.
            art: Schluessel aus RESETARTEN.
            t: Zeitpunkt (time.monotonic()).
        """
        self.epoche_abschliessen(grund)
        self.resets[art] += 1
        self.reset_liste.append((jetzt(), self.epoche, grund))
        self.epoche += 1
        self.reset_zeit = t
        self.warte_auf_start = True
        self.pending.clear()
        self.fertig.clear()
        self.fehler_in_folge = 0
        self.vorher_fehler = False
        for b in self.boards.values():
            b.drift = []
            b.fehlt_in_folge = 0
        self.ereignis(f"RESET -> Epoche {self.epoche}: {grund}")

    def reset(self, grund, art):
        """Den Wuerfel zuruecksetzen ('r' an die Quelle).

        Laeuft schon ein Reset, passiert nichts. Ist die Quelle nicht
        erreichbar, wird sie per picotool neu gestartet.

        Args:
            grund: Text fuer Protokoll und Bericht.
            art: Schluessel aus RESETARTEN.
        """
        t = time.monotonic()
        if self.warte_auf_start and t - self.reset_zeit < ERWARTET_S + 5:
            return      # laeuft schon
        self.neue_epoche(grund, art, t)
        if not self.boards[QUELLE].senden(b"r"):
            self.ereignis("Quelle nicht erreichbar -- Neustart per picotool")
            self.quelle_neu_starten()

    def quelle_neu_starten(self):
        """Die Quelle per picotool neu starten.

        Nach dem Neustart setzt sie den Wuerfel selbst zurueck; weil die
        Meldung dazu verloren gehen kann, wird nach dem Wiederverbinden ein
        'r' nachgeschickt.
        """
        self.quelle_reboots += 1
        subprocess.run([str(firmware.PICOTOOL), "reboot", "-f", "--ser",
                        self.boards[QUELLE].ser],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       timeout=20)
        # Nach dem Neustart setzt die Quelle den Wuerfel selbst zurueck,
        # die Meldung dazu verpassen wir aber womoeglich. Deshalb wird
        # nach dem Wiederverbinden ein 'r' nachgeschickt.
        self.reset_zeit = time.monotonic()

    def epoche_bestaetigt(self, t):
        """Die Quelle hat den Reset bestaetigt: Die Epoche laeuft.

        Args:
            t: Zeitpunkt der Bestaetigung.
        """
        self.warte_auf_start = False
        self.epoche_start = t
        self.letzter_wltx = t + EPOCH_S
        self.ep = {"nr": self.epoche, "start": jetzt(), "t": t,
                   "slots": 0, "fehler": 0}
        self.ereignis(f"Epoche {self.epoche} laeuft")

    def epoche_abschliessen(self, grund):
        """Die laufende Epoche abschliessen und ihre Drift festhalten.

        Args:
            grund: Warum sie endet.
        """
        if self.ep:
            self.ep["dauer"] = time.monotonic() - self.ep["t"]
            self.ep["ende"] = grund
            for b in self.boards.values():
                p = drift_ppm(b.drift)
                if p is not None:
                    b.ppm = p
                    b.ppm_alle.append(p)
            self.epochen.append(self.ep)
            self.ep = None

    def waechter(self, t):
        """Zeitgesteuerte Pruefungen, einmal je Schleifendurchlauf.

        Holt Resets nach, startet eine stumme Quelle neu, verbindet stumme
        Anschluesse neu, erkennt eine schweigende Quelle und beendet Epochen
        nach --max-epoche.

        Args:
            t: Jetzt (time.monotonic()).
        """
        if self.r_nachholen is not None and t >= self.r_nachholen:
            self.r_nachholen = None
            if self.warte_auf_start:
                self.boards[QUELLE].senden(b"r")
                self.reset_zeit = t
            else:
                self.reset("Quelle wieder verbunden", "quelle_neustart")
            return

        if self.warte_auf_start:
            if t - self.reset_zeit > 15:
                if self.quelle_reboots >= 5:
                    self.beenden("Quelle startet nicht mehr -- Abbruch")
                    return
                self.ereignis("Quelle bestaetigt den Reset nicht -- "
                              "Neustart per picotool")
                self.quelle_neu_starten()
            return

        self.quelle_reboots = 0

        # Ein offener, aber stummer Anschluss ist oft eine tote
        # Verbindung (beim Testen an 0011 beobachtet: Anschluss offen,
        # Board arbeitet im Netz, am PC kommt nichts an). Erst neu
        # verbinden, dann urteilen.
        if t - self.reset_zeit > ERWARTET_S:
            for b in self.boards.values():
                if b.fd is not None and t - b.letzte_daten > 2.5 * SLOT_S:
                    self.ereignis(f"Board {b.addr} liefert seit "
                                  f"{t - b.letzte_daten:.0f} s nichts -- "
                                  f"Verbindung wird neu aufgebaut")
                    self.sel.unregister(b.fd)
                    b.schliessen()

        if self.letzter_wltx is not None and t - self.letzter_wltx > 4 * SLOT_S:
            if not self.wltx_je_gesehen:
                self.still_resets_ohne_wltx += 1
                if self.still_resets_ohne_wltx >= 3:
                    self.beenden("Quelle liefert keine WLTX-Berichte -- laeuft "
                                 "die Lastbetrieb-Firmware? (--flashen)")
                    return
            self.reset("Quelle meldet nicht", "quelle_still")
            return

        if t - self.epoche_start > self.args.max_epoche * 60:
            self.reset(f"Epoche nach {self.args.max_epoche} min beendet",
                       "planmaessig")

    # ---------------- Slots ----------------

    def slots_abschliessen(self, t):
        """Slots auswerten, deren Berichte vollstaendig sind oder deren Frist um ist.

        Args:
            t: Jetzt (time.monotonic()).
        """
        for key in sorted(self.pending):
            e = self.pending[key]
            if len(e["teile"]) == len(self.boards) or t - e["t0"] > SLOT_FRIST_S:
                del self.pending[key]
                self.fertig.add(key)
                self.slot(key, e["teile"])
                if self.warte_auf_start:
                    break

    def slot(self, key, teile):
        """Einen Slot auswerten: Quelle, Knoten und Senke abgleichen.

        Fuehrt die Bilanz, schreibt die Zeile in slots.csv, misst den
        Uhrversatz und entscheidet ueber einen Reset (nach_slot()).

        Args:
            key: (epoche, durchlauf, slot).
            teile: Dict Adresse -> (Felder des Berichts, Ankunftszeit).
        """
        q = teile.get(QUELLE, (None,))[0]
        s = teile.get(SENKE, (None,))[0]
        fehlend = sorted(a for a in self.boards if a not in teile)

        # Fehlende Berichte je Board
        for a, b in self.boards.items():
            if a in teile:
                if b.ausgefallen:
                    self.ereignis(f"Knoten {a} meldet sich wieder")
                b.fehlt_in_folge = b.fehl_resets = 0
                b.ausgefallen = False
            else:
                b.fehlt_in_folge += 1
                if a in self.knoten:
                    self.knoten[a]["fehlt"] += 1

        # Uhrversatz aus den Ankunftszeiten
        spanne = None
        if q is not None:
            ts = teile[QUELLE][1]
            offs = [0.0]
            for a, (_, tb) in teile.items():
                b = self.boards[a]
                b.versatz = tb - ts
                b.drift.append((ts, b.versatz))
                if len(b.drift) > 3000:
                    del b.drift[:1000]
                offs.append(b.versatz)
            spanne = max(offs) - min(offs)
            self.spanne = spanne
            self.max_spanne = max(self.max_spanne, spanne)

        if q is None or s is None:
            self.n_unvollst += 1
            self.csv.writerow([jetzt(), *key, "", "", "unvollstaendig"]
                              + [""] * (6 + len(FEHLERARTEN))
                              + ["" if spanne is None else round(spanne * 1000, 1),
                                 " ".join(fehlend), ""])
            self.csvdatei.flush()
            self.nach_slot(fehlend, spanne, fehlerhaft=False)
            return

        Q, S = liste(q["ziele"]), liste(s["antworten"])
        luS, erS = liste(s["luecken"]), liste(s["erste"])
        fe = collections.Counter()
        beteiligt = set()
        erste_fehler = []

        for i, x in enumerate(T):
            a = adr(x)
            if luS[i]:
                fe["luecken"] += luS[i]
                beteiligt.add(a)
            if S[i] and erS[i] != 0:
                fe["anfang_verpasst"] += 1
                beteiligt.add(a)
            if a not in teile:
                continue
            n = teile[a][0]
            R, A = int(n["anfragen"]), int(n["antworten"])
            k = self.knoten[a]
            k["anfragen"] += R
            k["antworten"] += A
            self.knoten_warte[a] = max(self.knoten_warte[a], int(n["warte_max"]))
            self.knoten_schlange[a] = max(self.knoten_schlange[a],
                                          int(n["schlange_max"]))
            einzel = {
                "anfragen_verloren": abs(Q[i] - R),
                "antworten_verloren": abs(A - S[i]),
                "verworfen": int(n["verworfen"]),
                "offen": int(n["offen"]),
                "luecken": int(n["luecken"]),
                "fremd": int(n["fremd"]),
                "anfang_verpasst": int(R > 0 and int(n["erste"]) != 0),
            }
            for art, v in einzel.items():
                if v:
                    fe[art] += v
                    k[art] += v
                    beteiligt.add(a)
            ef = int(n.get("erster_fehler_us", -1))
            if ef >= 0:
                erste_fehler.append(
                    (ef, f"{a}@{ef / 1000:.3f}ms wort={n.get('wort')} "
                         f"pc={n.get('pc_fehler')} ziele={n.get('fremde_ziele')}"))

        if int(s["fremd"]):
            fe["fremd"] += int(s["fremd"])
        ef = int(s.get("erster_fehler_us", -1))
        if ef >= 0:
            erste_fehler.append((ef, f"1111@{ef / 1000:.3f}ms "
                                     f"ziele={s.get('fremde_ziele')}"))
        erste_fehler.sort()

        fehlerhaft = any(fe.values())
        route, angebot = q["route"], int(q["angebot"])
        warte = max((int(teile[adr(x)][0]["warte_max"]) for x in T
                     if adr(x) in teile), default=0)
        schlange = max((int(teile[adr(x)][0]["schlange_max"]) for x in T
                        if adr(x) in teile), default=0)
        rueck = int(q["rueckstand_us"])
        summe = int(s["summe"])

        self.n_slots += 1
        self.transaktionen += summe
        self.anfragen += int(q["gesendet"])
        self.max_warte = max(self.max_warte, warte)
        self.max_schlange = max(self.max_schlange, schlange)
        self.max_rueckstand = max(self.max_rueckstand, rueck)
        self.stufen[(route, angebot)].append(summe / FENSTER_S)
        if self.ep:
            self.ep["slots"] += 1

        if fehlerhaft:
            self.n_fehler += 1
            self.fehler.update(fe)
            self.stufen_fehler[(route, angebot)] += 1
            for a in beteiligt:
                self.knoten[a]["fehlerslots"] += 1
            if self.ep:
                self.ep["fehler"] += 1
            arten = ", ".join(f"{k}={v}" for k, v in fe.items() if v)
            a_txt = str(angebot) if angebot else "max"
            self.fehlerslots.append(
                f"{jetzt()}  E{key[0]} D{key[1]} S{key[2]:>2}  {route:<12} "
                f"{a_txt:>6}/s  {arten}"
                + (f"\n    zuerst: " + "; ".join(x for _, x in erste_fehler[:4])
                   if erste_fehler else ""))
            self.ereignis(f"Fehlerslot D{key[1]} S{key[2]} ({route}, "
                          f"{a_txt}/s): {arten}"
                          + (f" | zuerst {erste_fehler[0][1]}" if erste_fehler else ""))
        else:
            self.n_ok += 1
            if self.vorher_fehler:
                self.n_selbstheilung += 1

        self.csv.writerow(
            [jetzt(), *key, route, angebot,
             "fehler" if fehlerhaft else "ok", q["gesendet"], summe,
             round(summe / FENSTER_S)]
            + [fe[k] for k, _ in FEHLERARTEN]
            + [warte, schlange, rueck,
               "" if spanne is None else round(spanne * 1000, 1),
               " ".join(fehlend),
               erste_fehler[0][1] if erste_fehler else ""])
        self.csvdatei.flush()

        self.nach_slot(fehlend, spanne, fehlerhaft)

    def nach_slot(self, fehlend, spanne, fehlerhaft):
        """Nach jedem Slot entscheiden, ob zurueckgesetzt wird.

        Args:
            fehlend: Adressen ohne Bericht in diesem Slot.
            spanne: Spanne der Ankunftszeiten in s, oder None.
            fehlerhaft: Hatte der Slot Fehler?
        """
        self.vorher_fehler = fehlerhaft
        self.fehler_in_folge = self.fehler_in_folge + 1 if fehlerhaft else 0

        if self.fehler_in_folge >= self.args.fehler_reset:
            self.reset(f"{self.fehler_in_folge} Fehlerslot(s) in Folge", "fehler")
            return

        if spanne is not None and spanne * 1000 > self.args.max_versatz_ms:
            self.reset(f"Uhrversatz {spanne * 1000:.0f} ms", "uhrversatz")
            return

        for a in fehlend:
            b = self.boards[a]
            if b.fehlt_in_folge < 6 or b.ausgefallen:
                continue
            if b.fehl_resets < 2:
                b.fehl_resets += 1
                self.reset(f"Knoten {a} meldet seit 6 Slots nicht", "knoten_fehlt")
                return
            b.ausgefallen = True
            self.ereignis(f"Knoten {a} bleibt nach 2 Resets stumm -- "
                          f"gilt als ausgefallen, Messung laeuft ohne ihn weiter")

    # ---------------- Bericht ----------------

    def bericht(self):
        """bericht.md neu schreiben (atomar ueber eine temporaere Datei)."""
        t = time.monotonic()
        L = []
        w = L.append
        status = "laeuft" if self.laeuft else f"beendet ({self.ende_grund})"
        w("# Langzeittest Lastbetrieb\n")
        w(f"- **Status:** {status}")
        w(f"- **Start:** {self.start_wall}, **letzte Aktualisierung:** {jetzt()}")
        w(f"- **Laufzeit:** {dauer(t - self.start)}")
        w(f"- **Epoche:** {self.epoche}"
          + (f", laeuft seit {dauer(t - self.epoche_start)}"
             if self.epoche_start and not self.warte_auf_start else " (Reset laeuft)"))
        if self.spanne is not None:
            w(f"- **Uhrversatz (Spanne aller Boards):** aktuell "
              f"{self.spanne * 1000:.1f} ms, hoechstens {self.max_spanne * 1000:.1f} ms, "
              f"Grenze {self.args.max_versatz_ms:.0f} ms")
        kennungen = sorted(set(self.versionen.values()))
        if len(kennungen) == 1:
            w(f"- **Firmware:** {kennungen[0]} ({len(self.versionen)} Boards)")
        elif kennungen:
            w("- **Firmware: WARNUNG, verschiedene Staende:** " + "; ".join(
                f"{k}: " + " ".join(sorted(a for a, v in self.versionen.items()
                                           if v == k)) for k in kennungen))
        w(f"- **Firmware (aus WLTX):** Rotation {self.config.get('rot', '?')}, "
          f"Ziele {self.config.get('ziele', '?')}")
        ziele = int(self.args.ziele, 16)
        w(f"- **Ziele:** {ziele:04x} = "
          + ", ".join(adr(x) for x in T if ziele >> x & 1)
          + f"; **Routing:** {self.args.route}")
        w(f"- **Einstellungen:** Reset nach {self.args.fehler_reset} Fehlerslot(s) "
          f"in Folge, Epoche hoechstens {self.args.max_epoche} min, "
          f"Uhrversatz hoechstens {self.args.max_versatz_ms} ms, "
          f"Messfenster {FENSTER_S * 1000:.0f} ms je Slot")
        w("")

        w("## Gesamtbilanz\n")
        w("| | |")
        w("|---|---:|")
        pct = 100 * self.n_ok / self.n_slots if self.n_slots else 0
        w(f"| Slots ausgewertet | {self.n_slots} |")
        w(f"| davon fehlerfrei | {self.n_ok} ({pct:.3f} %) |")
        w(f"| fehlerhaft | {self.n_fehler} |")
        w(f"| fehlerfrei direkt nach einem Fehlerslot (Selbstheilung) | "
          f"{self.n_selbstheilung} |")
        w(f"| unvollstaendig (Quelle oder Senke fehlt) | {self.n_unvollst} |")
        w(f"| Anfragen gesendet | {self.anfragen:,} |")
        w(f"| Transaktionen abgeschlossen | {self.transaktionen:,} |")
        for k, name in FEHLERARTEN:
            w(f"| {name} | {self.fehler[k]} |")
        w(f"| laengste Wartezeit einer Antwort | {self.max_warte} us |")
        w(f"| laengste Warteschlange | {self.max_schlange} |")
        w(f"| groesster Rueckstand der Quelle (bei Ueberlast normal) | "
          f"{self.max_rueckstand} us |")
        w(f"| Resets insgesamt | {sum(self.resets.values())} |")
        w("")

        w("## Resets nach Grund\n")
        w("| Grund | Anzahl |")
        w("|---|---:|")
        for art, name in RESETARTEN.items():
            if self.resets[art]:
                w(f"| {name} | {self.resets[art]} |")
        w("")

        w("## Laststufen\n")
        w("| Route | Angebot/s | Slots | fehlerhaft | Antworten/s Median | Maximum |")
        w("|---|---:|---:|---:|---:|---:|")
        for (route, ang) in sorted(self.stufen, key=lambda k: (k[0], k[1] or 10**9)):
            v = self.stufen[(route, ang)]
            w(f"| {route} | {ang if ang else 'max'} | {len(v)} | "
              f"{self.stufen_fehler[(route, ang)]} | {statistics.median(v):,.0f} | "
              f"{max(v):,.0f} |")
        w("")

        w("## Knoten\n")
        w("Versatz = Ankunft des Slotberichts relativ zur Quelle (enthaelt "
          "USB-Laufzeit). Drift aus der Steigung des Versatzes ueber eine "
          "Epoche, + = Uhr langsamer als die Quelle.\n")
        w("| Knoten | Anfragen | Antworten | Fehlerslots | fremd | Luecken | "
          "Berichte fehlten | w.max us | Schl.max | Versatz ms | Drift ppm | Status |")
        w("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
        for a in [adr(x) for x in T] + [SENKE]:
            b = self.boards[a]
            k = self.knoten.get(a, collections.Counter())
            p = drift_ppm(b.drift)
            if p is None:
                p = b.ppm
            st = "ausgefallen" if b.ausgefallen else \
                ("kein USB" if b.fd is None else "ok")
            w(f"| {a} | {k['anfragen']:,} | {k['antworten']:,} | {k['fehlerslots']} | "
              f"{k['fremd']} | {k['luecken']} | {k['fehlt']} | "
              f"{self.knoten_warte.get(a, '')} | {self.knoten_schlange.get(a, '')} | "
              f"{'' if b.versatz is None else f'{b.versatz * 1000:+.1f}'} | "
              f"{'' if p is None else f'{p:+.1f}'} | {st} |")
        bq = self.boards[QUELLE]
        w(f"| {QUELLE} (Quelle) | {self.anfragen:,} | | | | | | | | 0 | 0 | "
          f"{'kein USB' if bq.fd is None else 'ok'} |")
        w("")

        w("## Epochen (letzte 15)\n")
        w("| Epoche | Start | Dauer | Slots | fehlerhaft | Ende |")
        w("|---:|---|---|---:|---:|---|")
        eps = list(self.epochen[-15:])
        if self.ep:
            eps.append(dict(self.ep, dauer=t - self.ep["t"], ende="laeuft"))
        for e in eps:
            w(f"| {e['nr']} | {e['start']} | {dauer(e['dauer'])} | {e['slots']} | "
              f"{e['fehler']} | {e['ende']} |")
        w("")

        w("## Letzte Resets\n")
        w("```")
        for z, ep, g in self.reset_liste:
            w(f"{z}  Epoche {ep}: {g}")
        w("```\n")

        w("## Letzte Fehlerslots\n")
        w("```")
        if not self.fehlerslots:
            w("keine")
        for z in self.fehlerslots:
            w(z)
        w("```\n")

        w("## Letzte Ereignisse\n")
        w("```")
        for z in self.ereignisse:
            w(z)
        w("```")

        tmp = self.verz / "bericht.md.tmp"
        tmp.write_text("\n".join(L) + "\n")
        os.replace(tmp, self.verz / "bericht.md")
        self.letzter_bericht = t

    # ---------------- Ablauf ----------------

    def beenden(self, grund):
        """Den Test beenden; die Hauptschleife laeuft danach aus.

        Args:
            grund: Text fuer Protokoll und Bericht.
        """
        if self.laeuft:
            self.laeuft = False
            self.ende_grund = grund
            self.ereignis(f"ENDE: {grund}")

    def lauf(self):
        # Relativ zum Projekt, damit kein Benutzer- oder Ordnername
        # in den Protokollen landet.
        """Hauptschleife: lesen, auswerten, bewachen, berichten -- bis zum Ende."""
        try:
            ablage = self.verz.resolve().relative_to(ROOT)
        except ValueError:
            ablage = self.verz.name
        self.ereignis(f"Langzeittest gestartet, Ablage {ablage}")
        self.geraete_pruefen()
        fehlt = [a for a, b in self.boards.items() if b.fd is None]
        if fehlt:
            self.ereignis(f"beim Start nicht am USB: {' '.join(fehlt)}")
        if self.boards[QUELLE].fd is None:
            sys.exit("Die Quelle haengt nicht am USB -- ohne sie kein Reset.")
        time.sleep(1)
        self.reset("Start", "start")

        ende = self.start + self.args.stunden * 3600 if self.args.stunden else None
        letzte_geraete = 0

        while self.laeuft:
            for key, _ in self.sel.select(timeout=0.2):
                self.lesen(key.data, time.monotonic())
            t = time.monotonic()
            if t - letzte_geraete > 0.5:
                self.geraete_pruefen()
                letzte_geraete = t
            if not self.warte_auf_start:
                self.slots_abschliessen(t)
            self.waechter(t)
            if ende and t > ende:
                self.beenden(f"geplante Dauer von {self.args.stunden} h erreicht")
            if t - self.letzter_bericht > 10 or (self.n_slots and
                                                  t - self.letzter_bericht > SLOT_S):
                self.bericht()

        self.epoche_abschliessen(self.ende_grund)
        self.bericht()
        for b in self.boards.values():
            b.schliessen()
        print(f"\nBericht: {self.verz / 'bericht.md'}")


def drift_ppm(pkte):
    """Drift einer Uhr aus der Steigung des Versatzes.

    Args:
        pkte: Liste von (t_quelle, versatz) in Sekunden.

    Returns:
        Drift in ppm (+ = langsamer als die Quelle), oder None bei weniger
        als 20 Punkten oder weniger als 120 s Messdauer.
    """
    if len(pkte) < 20 or pkte[-1][0] - pkte[0][0] < 120:
        return None
    xs = [p[0] for p in pkte]
    ys = [p[1] for p in pkte]
    mx, my = statistics.fmean(xs), statistics.fmean(ys)
    var = sum((x - mx) ** 2 for x in xs)
    if var == 0:
        return None
    return sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / var * 1e6


def main():
    """Kommandozeile auswerten, bei Bedarf flashen und den Test starten."""
    ap = argparse.ArgumentParser(description="Langzeittest im Lastbetrieb")
    ap.add_argument("--stunden", type=float, default=0,
                    help="geplante Dauer, 0 = bis Strg+C (Std.)")
    ap.add_argument("--fehler-reset", type=int, default=2,
                    help="Reset nach so vielen Fehlerslots in Folge (Std. 2)")
    ap.add_argument("--max-epoche", type=float, default=30,
                    help="Minuten bis zum planmaessigen Reset (Std. 30)")
    ap.add_argument("--max-versatz-ms", type=float, default=75,
                    help="groesste erlaubte Spanne der Slotgrenzen (Std. 75, "
                         "hart begrenzt durch das START-Fenster von 100)")
    ap.add_argument("--flashen", action="store_true",
                    help="vorher Lastbetrieb-Firmware bauen und alle flashen")
    ap.add_argument("--ziele", default="0x7FFE",
                    help="Ziele der Anfragen als Bitmaske ueber die Adresse "
                         "(Std. 0x7FFE = alle 14); wird gegen die Firmware geprueft")
    ap.add_argument("--route", choices=["beide", "e-cube", "ausgeglichen"],
                    default="beide", help="Routing (Std. beide im Wechsel)")
    ap.add_argument("--verz", default=str(
        ROOT / "messungen" / f"langzeit-{datetime.now():%Y%m%d-%H%M%S}"))
    args = ap.parse_args()

    if args.flashen:
        if not firmware.aufspielen("workload", ziele=args.ziele,
                                   route=args.route):
            sys.exit("Bauen oder Flashen fehlgeschlagen")
        time.sleep(3)

    lz = Langzeit(args)
    signal.signal(signal.SIGINT, lambda *_: lz.beenden("abgebrochen (Strg+C)"))
    signal.signal(signal.SIGTERM, lambda *_: lz.beenden("abgebrochen (SIGTERM)"))
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    lz.lauf()


if __name__ == "__main__":
    main()
