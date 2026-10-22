#!/usr/bin/env python3
"""Prueft, ob Code und Werkzeuge vollstaendig dokumentiert sind.

Aufruf::

    python3 tools/doku_pruefen.py [-v]

Regeln (DOKUMENTATION.md, Abschnitt "Konventionen im Code"):

Python (tools/*.py)
    Jedes Modul, jede Klasse und jede Funktion hat einen Docstring.
    Hat eine Funktion Parameter, nennt der Docstring sie unter
    ``Args:``; gibt sie einen Wert zurueck, beschreibt ``Returns:`` ihn.

C (common/, source/, transit/, sink/)
    Jede Datei beginnt mit einem Doxygen-Block mit ``@file``. Jede
    Funktion, jedes funktionsartige Makro und jeder ``typedef`` hat
    einen Doxygen-Kommentar (``/** ... */``) mit ``@brief``.
    Funktionen, die ein Header deklariert, werden dort dokumentiert,
    nicht an der Definition; ``static``-Funktionen an der Definition.

Doxygen (falls installiert)
    Zusaetzlich laeuft Doxygen mit der Doxyfile des Projekts; jede
    Warnung gilt als Befund. Doxygen ist strenger: Es verlangt auch
    Kommentare an Konstanten, dateiweiten Variablen und Struct-Feldern.

Liefert den Rueckgabewert 1, wenn etwas fehlt.
"""

import ast
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import ROOT  # noqa: E402

C_VERZEICHNISSE = ["common", "source", "transit", "sink"]

# Beginn einer Funktionsdefinition oder -deklaration in Spalte 0.
C_FUNKTION = re.compile(
    r"^(?:static\s+)?(?:inline\s+)?(?:const\s+)?"
    r"(?:void|bool|int|uint|uint8_t|uint16_t|uint32_t|uint64_t|int32_t|"
    r"char|float|double|PIO|[a-z_]+_t)\s*\*?\s*"
    r"([a-z_][a-z0-9_]*)\s*\(")
C_MAKRO = re.compile(r"^#define\s+([A-Z_][A-Z0-9_]*)\(")
C_TYPEDEF = re.compile(r"^typedef\b")


# ------------------------------------------------------------
# Python
# ------------------------------------------------------------

def _gibt_wert_zurueck(fn):
    """Prueft, ob eine Funktion irgendwo einen Wert zurueckgibt.

    Verschachtelte Funktionen zaehlen nicht mit.

    Args:
        fn: Knoten ``ast.FunctionDef``.

    Returns:
        True, wenn ein ``return <ausdruck>`` vorkommt.
    """
    stapel = list(fn.body)
    while stapel:
        n = stapel.pop()
        if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef,
                          ast.Lambda, ast.ClassDef)):
            continue
        if isinstance(n, ast.Return) and n.value is not None:
            if not (isinstance(n.value, ast.Constant) and n.value.value is None):
                return True
        stapel.extend(ast.iter_child_nodes(n))
    return False


def pruefe_python(datei):
    """Prueft eine Python-Datei.

    Args:
        datei: Pfad der Datei.

    Returns:
        Liste der Befunde als Text, leer wenn alles dokumentiert ist.
    """
    befunde = []
    baum = ast.parse(datei.read_text())
    if not ast.get_docstring(baum):
        befunde.append(f"{datei}: Modul ohne Docstring")
    for n in ast.walk(baum):
        if not isinstance(n, (ast.FunctionDef, ast.ClassDef)):
            continue
        ort = f"{datei}:{n.lineno} {n.name}"
        doc = ast.get_docstring(n)
        if not doc:
            befunde.append(f"{ort}: ohne Docstring")
            continue
        if isinstance(n, ast.FunctionDef):
            params = [a.arg for a in n.args.args + n.args.kwonlyargs
                      if a.arg not in ("self", "cls")]
            if n.args.vararg:
                params.append(n.args.vararg.arg)
            if params and "Args:" not in doc:
                befunde.append(f"{ort}: Parameter ohne Abschnitt Args:")
            if _gibt_wert_zurueck(n) and "Returns:" not in doc:
                befunde.append(f"{ort}: Rueckgabe ohne Abschnitt Returns:")
    return befunde


# ------------------------------------------------------------
# C
# ------------------------------------------------------------

def _kommentar_davor(zeilen, i):
    """Sucht den Kommentarblock direkt vor Zeile i.

    Args:
        zeilen: Zeilen der Datei.
        i: Index der Zeile mit der Deklaration.

    Returns:
        Text des Kommentarblocks oder None, wenn keiner direkt davor
        steht (Leerzeilen dazwischen zaehlen als Luecke).
    """
    j = i - 1
    if j < 0 or not zeilen[j].rstrip().endswith("*/"):
        return None
    while j >= 0 and "/*" not in zeilen[j]:
        j -= 1
    return "\n".join(zeilen[j:i]) if j >= 0 else None


def _ist_doxygen(block):
    """Prueft, ob ein Kommentarblock ein Doxygen-Kommentar mit @brief ist.

    Args:
        block: Text des Kommentarblocks oder None.

    Returns:
        True, wenn der Block mit ``/**`` beginnt und ``@brief`` enthaelt.
    """
    return bool(block) and block.lstrip().startswith("/**") and "@brief" in block


def _header_deklarationen():
    """Sammelt die Namen aller Funktionen, die ein Header deklariert.

    Returns:
        Menge der Funktionsnamen.
    """
    namen = set()
    for d in C_VERZEICHNISSE:
        for h in (ROOT / d).glob("*.h"):
            for z in h.read_text().splitlines():
                m = C_FUNKTION.match(z)
                if m and z.rstrip().endswith(";"):
                    namen.add(m.group(1))
    return namen


def pruefe_c(datei, deklariert):
    """Prueft eine C-Datei oder einen Header.

    Args:
        datei: Pfad der Datei.
        deklariert: Funktionsnamen mit Prototyp in einem Header.

    Returns:
        Liste der Befunde als Text, leer wenn alles dokumentiert ist.
    """
    befunde = []
    zeilen = datei.read_text().splitlines()
    if "@file" not in "\n".join(zeilen[:40]):
        befunde.append(f"{datei}: ohne @file-Block am Anfang")
    for i, z in enumerate(zeilen):
        m = C_FUNKTION.match(z)
        if m:
            name = m.group(1)
            if name == "main":
                continue
            prototyp = z.rstrip().endswith(";")
            if (datei.suffix == ".c" and not prototyp and
                    not z.startswith("static") and name in deklariert):
                continue        # im Header dokumentiert
            if not _ist_doxygen(_kommentar_davor(zeilen, i)):
                befunde.append(f"{datei}:{i + 1} {name}: ohne Doxygen-Kommentar")
            continue
        m = C_MAKRO.match(z)
        if m and datei.suffix == ".h":
            # Eine Gruppe aufeinanderfolgender Makros teilt sich einen
            # Kommentar (z.B. LINK_DATA .. LINK_READY).
            if i > 0 and C_MAKRO.match(zeilen[i - 1]):
                continue
            if not _ist_doxygen(_kommentar_davor(zeilen, i)):
                befunde.append(f"{datei}:{i + 1} {m.group(1)}: Makro ohne "
                               f"Doxygen-Kommentar")
            continue
        if C_TYPEDEF.match(z):
            if not _ist_doxygen(_kommentar_davor(zeilen, i)):
                befunde.append(f"{datei}:{i + 1} typedef ohne Doxygen-Kommentar")
    return befunde


# Hinweis von Doxygen selbst, keine Luecke im Code: Die deutschen
# Texte der Oberflaeche sind in Doxygen nicht ganz aktuell.
DOXYGEN_HINWEISE = ("The selected output language",)


def pruefe_doxygen():
    """Doxygen mit der Doxyfile des Projekts laufen lassen.

    Erzeugt nichts im Projekt: Die Ausgabe landet in einem temporaeren
    Verzeichnis. HTML bleibt eingeschaltet -- ohne HTML meldet Doxygen
    1.9.8 faelschlich fehlende Parameterbeschreibungen.

    Returns:
        Liste der Befunde (Doxygen-Warnungen); leer, wenn alles
        dokumentiert ist oder Doxygen fehlt.
    """
    if not shutil.which("doxygen"):
        return []
    with tempfile.TemporaryDirectory() as tmp:
        log = Path(tmp) / "warnungen.log"
        konfig = (ROOT / "Doxyfile").read_text() + (
            f"\nOUTPUT_DIRECTORY = {tmp}\nWARN_LOGFILE = {log}\n"
            "GENERATE_XML = NO\nQUIET = YES\n")
        subprocess.run(["doxygen", "-"], input=konfig, text=True, cwd=ROOT,
                       capture_output=True)
        zeilen = log.read_text().splitlines() if log.exists() else []
    return [f"Doxygen: {z}" for z in zeilen
            if "warning" in z and not any(h in z for h in DOXYGEN_HINWEISE)]


def main():
    """Prueft alle Dateien und gibt die Befunde aus.

    Returns:
        0, wenn alles dokumentiert ist, sonst 1.
    """
    ausfuehrlich = "-v" in sys.argv[1:]
    befunde = []
    for datei in sorted((ROOT / "tools").glob("*.py")):
        befunde += pruefe_python(datei)
    deklariert = _header_deklarationen()
    for d in C_VERZEICHNISSE:
        for datei in sorted((ROOT / d).glob("*.[ch]")):
            befunde += pruefe_c(datei, deklariert)
    befunde += pruefe_doxygen()

    for b in befunde:
        print(b.replace(str(ROOT) + "/", ""))
    if befunde:
        print(f"\n{len(befunde)} Stelle(n) ohne vollstaendige Dokumentation.")
        return 1
    if ausfuehrlich:
        print("Alles dokumentiert" + ("." if shutil.which("doxygen") else
                                      " (Doxygen nicht installiert, nicht geprueft)."))
    return 0


if __name__ == "__main__":
    sys.exit(main())
