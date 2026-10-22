"""Gemeinsame Bausteine der Werkzeuge in tools/.

Verwendung::

    from cubelog import ROOT, konst, adr, liste, felder, protokoll

- Projektpfade
- Konstanten aus den Headern in common/ (eine Quelle der Wahrheit)
- Zuordnung Adresse -> Seriennummer / USB-Port (tools/*.map)
- Protokollzeilen der Boards lesen und in Felder zerlegen

Nur Standardbibliothek.
"""

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
COMMON = ROOT / "common"
TOOLS = ROOT / "tools"
MESSUNGEN = ROOT / "messungen"
BUILD = ROOT / "build"

QUELLE, SENKE = "0000", "1111"
TRANSIT = [format(x, "04b") for x in range(1, 15)]
ALLE = [QUELLE] + TRANSIT + [SENKE]


def adr(x):
    """Adresse als vier Ziffern.

    Args:
        x: Adresse 0..15.

    Returns:
        Text wie '0110' fuer 6.
    """
    return format(x, "04b")


def konst(datei, name):
    """Ganzzahlige Konstante aus einem Header in common/ lesen.

    Args:
        datei: Dateiname in common/, z.B. 'slot.h'.
        name: Name des #define.

    Returns:
        Wert als int.

    Raises:
        KeyError: Die Konstante steht nicht in der Datei.
    """
    text = (COMMON / datei).read_text()
    m = re.search(rf"^#define {name}\s+(\d+)u?\b", text, re.M)
    if not m:
        raise KeyError(f"{name} nicht in common/{datei}")
    return int(m.group(1))


# ------------------------------------------------------------
# Zeitplan (common/slot.h)
# ------------------------------------------------------------

SLOT_MS = konst("slot.h", "SLOT_MS")
SLOT_START_MS = konst("slot.h", "SLOT_START_MS")
SLOT_GUARD_MS = konst("slot.h", "SLOT_GUARD_MS")
SLOT_EPOCH_MS = konst("slot.h", "SLOT_EPOCH_MS")
SLOT_SEND_MS = SLOT_MS - SLOT_START_MS - SLOT_GUARD_MS


# ------------------------------------------------------------
# Zuordnung Adresse -> Board
# ------------------------------------------------------------

def _map(name):
    """Zuordnungsdatei in tools/ lesen.

    Je Zeile 'Adresse Wert'; Zeilen mit '#' am Anfang werden uebergangen.

    Args:
        name: Dateiname in tools/, z.B. 'boards.map'.

    Returns:
        Dict Adresse -> Wert; leer, wenn die Datei fehlt.
    """
    pfad = TOOLS / name
    if not pfad.exists():
        return {}
    eintraege = {}
    for zeile in pfad.read_text().splitlines():
        teile = zeile.split()
        if len(teile) >= 2 and not teile[0].startswith("#"):
            eintraege[teile[0]] = teile[1]
    return eintraege


def seriennummern():
    """Zuordnung Adresse -> Flash-Seriennummer (tools/boards.map).

    Returns:
        Dict, z.B. {'0000': 'E66368...', ...}; leer ohne boards.map.
    """
    return _map("boards.map")


def ports():
    """Zuordnung Adresse -> USB-Port als sysfs-Pfad (tools/ports.map).

    Returns:
        Dict, z.B. {'0000': '1-2.3', ...}; leer ohne ports.map.
    """
    return _map("ports.map")


# ------------------------------------------------------------
# Protokollzeilen
# ------------------------------------------------------------

# schluessel=wert; Werte duerfen Listen (1,2,3), Wege (0000>0001),
# Paare (3:17) und Vorzeichen enthalten.
FELD = re.compile(r"(\w+)=([-\w>,.:]+)")

# Rohprotokolle von langzeit.py tragen vorn "E<epoche> <datum> <zeit> ".
_LZ_PREFIX = re.compile(r"^E(\d+) \d{4}-\d\d-\d\d \d\d:\d\d:\d\d ")


def felder(zeile):
    """Eine Protokollzeile in ihre schluessel=wert-Felder zerlegen.

    Args:
        zeile: z.B. 'WLTX slot=3 route=e-cube ...'.

    Returns:
        Dict mit Textwerten, z.B. {'slot': '3', 'route': 'e-cube', ...}.
    """
    return dict(FELD.findall(zeile))


def liste(wert):
    """Kommagetrennte Zahlen in eine Liste wandeln.

    Args:
        wert: z.B. '1,2,3'.

    Returns:
        Liste von int, z.B. [1, 2, 3].
    """
    return [int(v) for v in wert.split(",") if v]


def zeilen(datei):
    """Zeilen eines Protokolls lesen.

    Rohprotokolle von langzeit.py tragen vorn 'E<epoche> <datum> <zeit> ';
    dieser Vorspann wird abgetrennt.

    Args:
        datei: Pfad der Protokolldatei.

    Yields:
        Paare (epoche, zeile); epoche ist None, wenn die Zeile keinen
        Vorspann von langzeit.py hat.
    """
    for roh in Path(datei).read_text(errors="replace").splitlines():
        m = _LZ_PREFIX.match(roh)
        if m:
            yield int(m.group(1)), roh[m.end():].strip()
        else:
            yield None, roh.strip()


def protokoll(verz, praefixe=None):
    """Alle Protokollzeilen eines Messverzeichnisses lesen.

    Gesucht wird in <verz>/*.log und, fuer Laeufe von langzeit.py, in
    <verz>/roh/*.log.

    Args:
        verz: Messverzeichnis.
        praefixe: Tupel von Zeilenanfaengen; nur passende Zeilen werden
            geliefert. None liefert alle.

    Yields:
        Tripel (board, epoche, zeile); board ist der Dateiname ohne
        Endung (Adresse), epoche wie bei zeilen().
    """
    verz = Path(verz)
    dateien = sorted(verz.glob("*.log")) + sorted((verz / "roh").glob("*.log"))
    for datei in dateien:
        for epoche, zeile in zeilen(datei):
            if praefixe and not zeile.startswith(praefixe):
                continue
            yield datei.stem, epoche, zeile
