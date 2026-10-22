#!/usr/bin/env python3
"""
Firmware bauen und auf die Boards bringen -- der einzige Weg dafuer.
Alle anderen Werkzeuge (bench, cube, bootsel, langzeit.py) rufen ihn auf.

    firmware.py bauen      [--workload | --nodetest ADR|alle]
                           [--ziele MASKE] [--route R] [--rot N]
    firmware.py flashen    [--uf2 DATEI] [--ser SER] [--erzwingen]
                           [alle | ADR ...]
    firmware.py aufspielen [Bauoptionen] [alle | ADR ...]

Bauen
-----
Setzt bei jedem Aufruf ALLE Testmodus-Optionen ausdruecklich. CMake
merkt sich Optionen im Cache; wer nur einen Teil setzt, baut sonst
leicht mit Resten des vorigen Laufs.

Flashen
-------
picotool schreibt NIE in den Flash. Ein abgebrochenes "picotool load"
hat frueher halbe Images hinterlassen, mit denen Boards nicht mehr bis
zum USB kamen. Je Board:

  1. Board identifizieren: ueber die Flash-Seriennummer
     (tools/boards.map), solange Firmware laeuft. Der USB-Produktname
     muss zur Adresse passen, sonst wird abgebrochen (--erzwingen
     hebt das auf).
  2. In den BOOTSEL-Modus schicken: die USB-Konsole des Boards kurz
     auf 1200 Baud stellen -- das Pico SDK startet daraufhin den
     Boot-ROM. Das trifft genau dieses Board, weil es ueber seinen
     eigenen Anschluss geht; picotool ("reboot -u -f") nur, wenn das
     nicht wirkt. Steht das Board schon im BOOTSEL-Modus, entfaellt
     der Schritt.
  3. Das BOOTSEL-Laufwerk zuordnen: ueber den USB-Port
     (tools/ports.map), denn die Seriennummer des Boot-ROMs ist nicht
     eindeutig. Ohne ports.map darf es nur ein BOOTSEL-Geraet geben.
  4. Auf das Laufwerk warten und es einhaengen. Das Blockgeraet
     erscheint erst rund 1 s nach dem Moduswechsel, und udisks nimmt
     es noch etwas spaeter an -- ein sofortiger Versuch scheitert.
  5. UF2 kopieren. Der Boot-ROM startet erst, wenn alle Bloecke da
     sind; eine abgebrochene Kopie laesst das Board im BOOTSEL-Modus.
  6. Warten, bis das Board mit seiner Seriennummer und dem richtigen
     Produktnamen zurueck ist -- bzw. nach flash_nuke wieder im
     BOOTSEL-Modus steht.

Die Quelle kommt immer ZULETZT dran. Nach dem Start setzt sie den
Wuerfel ueber die RUN-Leitung zurueck, sobald sie eine Konsole hat oder
nach 8 s Warten darauf. Ein Knoten, der in diesem Moment im
BOOTSEL-Modus steht, startet dabei seine alte Firmware -- frueher traf
das regelmaessig 0010, das drei Boards nach der Quelle an der Reihe
war. Nach der Quelle oeffnet flashen() deshalb kurz deren Konsole, damit
der Reset sofort kommt, und wartet, bis alle Knoten wieder da sind.
"""

import argparse
import glob
import os
import shutil
import subprocess
import sys
import termios
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import ROOT, BUILD, TOOLS, QUELLE, SENKE, ALLE, seriennummern, ports  # noqa: E402

HOME = Path.home()
PICOTOOL = HOME / ".pico-sdk/picotool/2.3.0/picotool/picotool"
NUKE = TOOLS / "flash_nuke.uf2"


# ------------------------------------------------------------
# Bauen
# ------------------------------------------------------------

def umgebung():
    env = dict(os.environ)
    env["PATH"] = (f"{HOME}/.pico-sdk/cmake/v4.3.4/bin:"
                   f"{HOME}/.pico-sdk/ninja/v1.13.2:" + env.get("PATH", ""))
    env.setdefault("PICO_SDK_PATH", f"{HOME}/.pico-sdk/sdk/2.3.0")
    return env


def bauen(modus="bench", dut="alle", ziele="0x7FFE", route="beide", rot=0,
          log=print):
    """modus: bench | workload | nodetest. Liefert True bei Erfolg."""
    optionen = [
        f"-DCUBE_NODETEST={dut if modus == 'nodetest' else ''}",
        f"-DCUBE_WORKLOAD={'ON' if modus == 'workload' else 'OFF'}",
        f"-DCUBE_WL_TARGETS={ziele}",
        f"-DCUBE_WL_ROT={rot}",
        f"-DCUBE_WL_ECUBE_ONLY={'ON' if route == 'e-cube' else 'OFF'}",
        f"-DCUBE_WL_BALANCED_ONLY={'ON' if route == 'ausgeglichen' else 'OFF'}",
    ]
    beschreibung = {"bench": "Einzelpfad-Benchmark",
                    "workload": f"Lastbetrieb (Ziele {ziele}, Routing {route}, "
                                f"Rotation {rot})",
                    "nodetest": f"Knotentest {dut}"}[modus]
    log(f"Baue {beschreibung} ...")
    for befehl in (["cmake", "-S", str(ROOT), "-B", str(BUILD)] + optionen,
                   ["cmake", "--build", str(BUILD), "-j8"]):
        r = subprocess.run(befehl, env=umgebung(), capture_output=True, text=True)
        if r.returncode != 0:
            log("Bauen fehlgeschlagen:")
            log("\n".join((r.stdout + r.stderr).splitlines()[-25:]))
            return False
    return True


def uf2_fuer(adresse):
    if adresse == QUELLE:
        return BUILD / "source" / "cube_source.uf2"
    if adresse == SENKE:
        return BUILD / "sink" / "cube_sink.uf2"
    return BUILD / "transit" / f"cube_transit_{adresse}.uf2"


# ------------------------------------------------------------
# USB-Zustand eines Boards
# ------------------------------------------------------------

def produktname(adresse):
    """Teil des USB-Namens, den die Firmware dieser Adresse meldet."""
    if adresse == QUELLE:
        return "Cube_Source_0000"
    if adresse == SENKE:
        return "Cube_Sink_1111"
    return f"Cube_Transit_{adresse}"


def tty(ser):
    """Geraetelink eines Boards mit laufender Firmware, sonst None."""
    treffer = glob.glob(f"/dev/serial/by-id/*_{ser}-if00")
    return treffer[0] if treffer else None


def _sysfs(port, datei):
    try:
        return (Path("/sys/bus/usb/devices") / port / datei).read_text().strip()
    except OSError:
        return None


def ist_bootsel(port):
    return (_sysfs(port, "idVendor") == "2e8a" and
            _sysfs(port, "idProduct") == "0003")


def bootsel_ports():
    """Alle USB-Ports, an denen gerade ein Board im BOOTSEL-Modus haengt."""
    return sorted(p.name for p in Path("/sys/bus/usb/devices").iterdir()
                  if ":" not in p.name and ist_bootsel(p.name))


def partition(port):
    """Partition des BOOTSEL-Laufwerks an einem Port, sobald sie da ist."""
    bloecke = glob.glob(f"/sys/bus/usb/devices/{port}/{port}:1.0/"
                        f"host*/target*/*/block/*")
    if not bloecke:
        return None
    dev = f"/dev/{Path(bloecke[0]).name}1"
    return dev if os.path.exists(dev) else None


def per_1200_baud(geraet):
    """Board ueber seine USB-Konsole in den BOOTSEL-Modus schicken."""
    try:
        fd = os.open(geraet, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            attr = termios.tcgetattr(fd)
            attr[4] = attr[5] = termios.B1200
            termios.tcsetattr(fd, termios.TCSANOW, attr)
        finally:
            os.close(fd)
    except OSError:
        pass        # das Board startet schon neu -- gewollt


def per_picotool(ser):
    subprocess.run([str(PICOTOOL), "reboot", "-u", "-f", "--ser", ser],
                   capture_output=True, text=True, timeout=20)


def mountpunkt(dev):
    r = subprocess.run(["findmnt", "-rn", "-o", "TARGET", "-S", dev],
                       capture_output=True, text=True)
    return r.stdout.strip().splitlines()[0] if r.stdout.strip() else None


def warten(bedingung, frist, schritt=0.2):
    """bedingung() wiederholt pruefen; liefert ihr erstes wahres Ergebnis."""
    ende = time.monotonic() + frist
    while True:
        wert = bedingung()
        if wert or time.monotonic() > ende:
            return wert
        time.sleep(schritt)


def einhaengen(dev, frist=20, abbruch=lambda: False):
    """
    Laufwerk einhaengen; liefert den Mountpunkt oder None. Die
    Desktop-Oberflaeche haengt RPI-RP2-Laufwerke oft selbst ein --
    dann wird deren Mountpunkt verwendet. abbruch() beendet das Warten
    vorzeitig (Board hat den BOOTSEL-Modus verlassen).
    """
    ABBRUCH = object()

    def versuch():
        if abbruch():
            return ABBRUCH
        m = mountpunkt(dev)
        if m:
            return m
        subprocess.run(["udisksctl", "mount", "-b", dev],
                       capture_output=True, text=True)
        return mountpunkt(dev)

    m = warten(versuch, frist, schritt=0.5)
    return None if m is ABBRUCH else m


# ------------------------------------------------------------
# Ein Board flashen
# ------------------------------------------------------------

class FlashFehler(Exception):
    pass


class ZurueckInFirmware(FlashFehler):
    pass


def flash_board(adresse, uf2, ser=None, erzwingen=False, log=print):
    """
    Ein Board flashen. Verlaesst es den BOOTSEL-Modus, bevor das
    Laufwerk eingehaengt ist -- etwa weil die Quelle gerade den
    Wuerfel zuruecksetzt --, beginnt der Vorgang von vorn (bis zu
    dreimal).
    """
    for durchgang in range(1, 4):
        try:
            return _flash_board(adresse, uf2, ser, erzwingen, log)
        except ZurueckInFirmware as e:
            log(f"    Durchgang {durchgang}: {e} -- noch einmal")
    raise FlashFehler("verlaesst den BOOTSEL-Modus immer wieder von selbst")


def _flash_board(adresse, uf2, ser, erzwingen, log):
    ser = ser or seriennummern().get(adresse)
    port = ports().get(adresse)
    nach_flash_bootsel = Path(uf2).resolve() == NUKE.resolve()

    if not Path(uf2).exists():
        raise FlashFehler(f"kein Image: {uf2}")

    def zurueck():
        # Wieder mit Firmware am USB statt im BOOTSEL-Modus?
        return ser and tty(ser) and not (port and ist_bootsel(port))

    # 1./2. In den BOOTSEL-Modus bringen
    if port and ist_bootsel(port):
        log("    steht schon im BOOTSEL-Modus")
    else:
        if not ser:
            raise FlashFehler("keine Seriennummer in tools/boards.map")
        geraet = tty(ser)
        if not geraet:
            raise FlashFehler("weder mit Firmware am USB noch im BOOTSEL-Modus")
        if not erzwingen and produktname(adresse) not in geraet:
            raise FlashFehler(f"meldet sich als {Path(geraet).name} -- falsches "
                              f"Board? (--erzwingen, wenn gewollt)")
        if not port:
            andere = bootsel_ports()
            if andere:
                raise FlashFehler(f"ohne ports.map darf kein anderes Board im "
                                  f"BOOTSEL-Modus sein (Ports {', '.join(andere)})")
        for versuch, weg in enumerate(("1200 Baud", "1200 Baud", "picotool"), 1):
            if weg == "picotool":
                per_picotool(ser)
            elif tty(ser):
                per_1200_baud(tty(ser))
            if port:
                ok = warten(lambda: ist_bootsel(port), 5)
            else:
                ok = warten(lambda: len(bootsel_ports()) == 1, 5)
            if ok:
                break
            log(f"    Versuch {versuch} ({weg}): nicht im BOOTSEL-Modus")
        else:
            raise FlashFehler("geht nicht in den BOOTSEL-Modus")
        if not port:
            port = bootsel_ports()[0]

    # 3./4. Laufwerk einhaengen
    dev = warten(lambda: partition(port) or zurueck(), 10)
    if not dev or zurueck():
        if zurueck():
            raise ZurueckInFirmware("hat den BOOTSEL-Modus von selbst verlassen")
        raise FlashFehler(f"kein BOOTSEL-Laufwerk an Port {port}")
    mnt = einhaengen(dev, abbruch=zurueck)
    if not mnt:
        if zurueck():
            raise ZurueckInFirmware("hat den BOOTSEL-Modus von selbst verlassen")
        raise FlashFehler(f"Laufwerk {dev} laesst sich nicht einhaengen")

    # 5. Kopieren
    try:
        shutil.copyfile(uf2, Path(mnt) / Path(uf2).name)
        os.sync()
    except OSError as e:
        # Startet das Board schon waehrend sync neu, verschwindet das
        # Laufwerk -- das ist kein Fehler, solange es zurueckkommt.
        log(f"    Hinweis beim Kopieren: {e}")

    # 6. Rueckkehr pruefen
    if nach_flash_bootsel:
        time.sleep(1)
        if not warten(lambda: ist_bootsel(port) and partition(port), 20):
            raise FlashFehler("nach flash_nuke nicht wieder im BOOTSEL-Modus")
        return
    if not ser:
        log("    keine Seriennummer bekannt -- Rueckkehr nicht pruefbar")
        return
    geraet = warten(lambda: tty(ser), 30, schritt=0.5)
    if not geraet:
        raise FlashFehler("nach dem Flashen nicht zurueckgekommen")
    if not erzwingen and produktname(adresse) not in geraet:
        raise FlashFehler(f"kam als {Path(geraet).name} zurueck -- falsches Image?")


def wuerfelreset_abwarten(log=print):
    """
    Die frisch geflashte Quelle ihren Start-Reset sofort ausfuehren
    lassen und warten, bis alle Knoten danach wieder am USB sind.
    """
    sers = seriennummern()
    quelle = tty(sers.get(QUELLE, "-"))
    if not quelle:
        return
    try:
        fd = os.open(quelle, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        time.sleep(2.0)             # Konsole offen -> Reset nach ~0,6 s
        os.close(fd)
    except OSError:
        pass
    knoten = [s for a, s in sers.items() if a != QUELLE]
    time.sleep(1.0)
    if warten(lambda: all(tty(s) for s in knoten), 20, schritt=0.5):
        log("Wuerfel nach dem Start der Quelle zurueckgesetzt, alle Knoten da")
    else:
        fehlt = [a for a, s in sers.items() if a != QUELLE and not tty(s)]
        log(f"nach dem Wuerfel-Reset nicht am USB: {' '.join(fehlt)}")


def flashen(adressen, uf2=None, ser=None, erzwingen=False, log=print):
    """Boards nacheinander flashen. Liefert die Liste der Fehlschlaege."""
    # Die Quelle zuletzt: Ihr Wuerfel-Reset beim Start soll keinen
    # Knoten mitten im Flashen treffen.
    adressen = sorted(adressen, key=lambda a: a == QUELLE)
    fehl = []
    for a in adressen:
        datei = uf2 or uf2_fuer(a)
        log(f"{a}: {Path(datei).name}")
        try:
            flash_board(a, datei, ser=ser, erzwingen=erzwingen, log=log)
            log("    ok")
            if a == QUELLE and not uf2:
                wuerfelreset_abwarten(log)
        except (FlashFehler, subprocess.TimeoutExpired) as e:
            log(f"    FEHLGESCHLAGEN: {e}")
            fehl.append(a)
    if len(adressen) > 1:
        log(f"{len(adressen) - len(fehl)} von {len(adressen)} Boards geflasht"
            + (f", fehlgeschlagen: {' '.join(fehl)}" if fehl else ""))
    return fehl


def aufspielen(modus="bench", adressen=None, log=print, **bauoptionen):
    """Bauen und auf die Boards bringen. Liefert True bei vollem Erfolg."""
    if not bauen(modus, log=log, **bauoptionen):
        return False
    return not flashen(adressen or ALLE, log=log)


# ------------------------------------------------------------
# Aufruf von der Kommandozeile
# ------------------------------------------------------------

def _bauoptionen(ap):
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--workload", action="store_true", help="Lastbetrieb")
    g.add_argument("--nodetest", metavar="ADR",
                   help="Knotentest fuer Adresse (z.B. 1110) oder 'alle'")
    ap.add_argument("--ziele", default="0x7FFE",
                    help="Lastbetrieb: Ziele als Bitmaske (Std. 0x7FFE)")
    ap.add_argument("--route", choices=["beide", "e-cube", "ausgeglichen"],
                    default="beide", help="Lastbetrieb: Routing (Std. beide)")
    ap.add_argument("--rot", type=int, default=0,
                    help="Lastbetrieb: Dimensionen rotieren, 0..3 (Std. 0)")


def _adressen(werte):
    if not werte or werte == ["alle"]:
        return list(ALLE)
    for a in werte:
        if a not in ALLE:
            sys.exit(f"unbekannte Adresse: {a}")
    return werte


def main():
    ap = argparse.ArgumentParser(description="Firmware bauen und flashen")
    sub = ap.add_subparsers(dest="befehl", required=True)

    b = sub.add_parser("bauen", help="Firmware bauen")
    _bauoptionen(b)

    f = sub.add_parser("flashen", help="Boards flashen")
    f.add_argument("--uf2", help="ein Image fuer alle genannten Boards "
                                 "(z.B. tools/flash_nuke.uf2)")
    f.add_argument("--ser", help="Seriennummer statt boards.map (nur ein Board)")
    f.add_argument("--erzwingen", action="store_true",
                   help="Produktnamen nicht pruefen")
    f.add_argument("adressen", nargs="*", help="Adressen oder 'alle' (Std.)")

    a = sub.add_parser("aufspielen", help="bauen und alle Boards flashen")
    _bauoptionen(a)
    a.add_argument("adressen", nargs="*", help="Adressen oder 'alle' (Std.)")

    args = ap.parse_args()

    if args.befehl in ("bauen", "aufspielen"):
        modus = ("nodetest" if args.nodetest else
                 "workload" if args.workload else "bench")
        opts = dict(dut=args.nodetest or "alle", ziele=args.ziele,
                    route=args.route, rot=args.rot)
        if args.befehl == "bauen":
            return 0 if bauen(modus, **opts) else 1
        ok = aufspielen(modus, _adressen(args.adressen), **opts)
        return 0 if ok else 1

    adressen = _adressen(args.adressen)
    if args.ser and len(adressen) != 1:
        sys.exit("--ser nur zusammen mit genau einer Adresse")
    return 1 if flashen(adressen, uf2=args.uf2, ser=args.ser,
                        erzwingen=args.erzwingen) else 0


if __name__ == "__main__":
    sys.exit(main())
