"""Shared building blocks of the tools in tools/.

Usage::

    from cubelog import ROOT, const, addr, numbers, fields, log_lines

- project paths
- constants from the headers in common/ (one source of truth)
- mapping address -> serial number / USB port (tools/*.map)
- reading the boards' log lines and splitting them into fields
- reading logs written by the earlier German firmware and tools

Standard library only.
"""

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
COMMON = ROOT / "common"
TOOLS = ROOT / "tools"
MEASUREMENTS = ROOT / "measurements"
BUILD = ROOT / "build"

SOURCE, SINK = "0000", "1111"
TRANSIT = [format(x, "04b") for x in range(1, 15)]
ALL = [SOURCE] + TRANSIT + [SINK]


def addr(x):
    """Address as four digits.

    Args:
        x: Address 0..15.

    Returns:
        Text like '0110' for 6.
    """
    return format(x, "04b")


def const(file, name):
    """Read an integer constant from a header in common/.

    Args:
        file: File name in common/, e.g. 'slot.h'.
        name: Name of the #define.

    Returns:
        Value as int.

    Raises:
        KeyError: The constant is not in the file.
    """
    text = (COMMON / file).read_text()
    m = re.search(rf"^#define {name}\s+(\d+)u?\b", text, re.M)
    if not m:
        raise KeyError(f"{name} not in common/{file}")
    return int(m.group(1))


# ------------------------------------------------------------
# Schedule (common/slot.h)
# ------------------------------------------------------------

SLOT_MS = const("slot.h", "SLOT_MS")
SLOT_START_MS = const("slot.h", "SLOT_START_MS")
SLOT_GUARD_MS = const("slot.h", "SLOT_GUARD_MS")
SLOT_EPOCH_MS = const("slot.h", "SLOT_EPOCH_MS")
SLOT_SEND_MS = SLOT_MS - SLOT_START_MS - SLOT_GUARD_MS


# ------------------------------------------------------------
# Mapping address -> board
# ------------------------------------------------------------

def _map(name):
    """Read a mapping file in tools/.

    One 'address value' per line; lines starting with '#' are skipped.

    Args:
        name: File name in tools/, e.g. 'boards.map'.

    Returns:
        Dict address -> value; empty if the file is missing.
    """
    path = TOOLS / name
    if not path.exists():
        return {}
    entries = {}
    for line in path.read_text().splitlines():
        parts = line.split()
        if len(parts) >= 2 and not parts[0].startswith("#"):
            entries[parts[0]] = parts[1]
    return entries


def serials():
    """Mapping address -> flash serial number (tools/boards.map).

    Returns:
        Dict, e.g. {'0000': 'E66368...', ...}; empty without boards.map.
    """
    return _map("boards.map")


def ports():
    """Mapping address -> USB port as a sysfs path (tools/ports.map).

    Returns:
        Dict, e.g. {'0000': '1-2.3', ...}; empty without ports.map.
    """
    return _map("ports.map")


# ------------------------------------------------------------
# Logs of the earlier German firmware and tools
# ------------------------------------------------------------

# Field names of the German firmware -> English. Applied by fields(),
# so every analysis reads old and new logs alike.
OLD_KEYS = {
    "durchlauf": "pass", "von": "from", "nach": "to", "weg": "path",
    "empfangen": "received", "gesendet": "sent", "luecken": "gaps",
    "erste": "first", "stau": "full", "takte": "loops", "knoten": "node",
    "kennungen": "markers", "eingaenge": "inputs",
    "ziele_maske": "target_mask", "angebot": "offered",
    "rueckstand_us": "backlog_us", "ziele": "targets",
    "anfragen": "requests", "antworten": "responses",
    "verworfen": "dropped", "offen": "open", "warte_mittel": "wait_mean",
    "warte_max": "wait_max", "schlange_max": "queue_max",
    "fremd": "stray",
    "fremde_ziele": "stray_targets", "erster_fehler_us": "first_error_us",
    "wort": "word", "pc_fehler": "pc_error", "pc_ende": "pc_end",
    "summe": "total", "lokal": "local", "einspeisen": "inject",
    "eingespeist": "injected", "einspeise_stau": "inject_full",
    "modus": "mode",
}

# Field values of the German firmware -> English.
OLD_VALUES = {"ausgeglichen": "balanced", "beide": "both", "alle": "all"}

# Restart marker of the source after a cube reset; before it the
# clocks of the boards do not run in sync.
RESTART = ("=== Single-path benchmark restarted", "=== Workload restarted",
           "=== Node test restarted",
           # German firmware
           "=== Einzelpfad-Benchmark neu gestartet",
           "=== Lastbetrieb neu gestartet", "=== Knotentest neu gestartet")

# Start banner of a test mode on the source (after its own boot).
MODE_BANNER = ("=== Single-path benchmark", "=== Workload", "=== Node test",
               # German firmware
               "=== Einzelpfad", "=== Lastbetrieb", "=== Knotentest")

# Boot banner of every board ("PIO cube source (node 0000)" ...).
BOOT_BANNER = "PIO cube "


# ------------------------------------------------------------
# Log lines
# ------------------------------------------------------------

# key=value; values may contain lists (1,2,3), routes (0000>0001),
# pairs (3:17) and signs.
FIELD = re.compile(r"(\w+)=([-\w>,.:;]+)")

# Raw logs of longrun.py carry "E<epoch> <date> <time> " in front.
_LR_PREFIX = re.compile(r"^E(\d+) \d{4}-\d\d-\d\d \d\d:\d\d:\d\d ")


def fields(line):
    """Split a log line into its key=value fields.

    Field names and values of the earlier German firmware are
    translated (OLD_KEYS, OLD_VALUES).

    Args:
        line: e.g. 'WLTX slot=3 route=e-cube ...'.

    Returns:
        Dict with text values, e.g. {'slot': '3', 'route': 'e-cube', ...}.
    """
    return {OLD_KEYS.get(k, k): OLD_VALUES.get(v, v)
            for k, v in FIELD.findall(line)}


def numbers(value):
    """Turn comma separated numbers into a list.

    Args:
        value: e.g. '1,2,3'.

    Returns:
        List of int, e.g. [1, 2, 3].
    """
    return [int(v) for v in value.split(",") if v]


def lines(file):
    """Read the lines of a log.

    Raw logs of longrun.py carry 'E<epoch> <date> <time> ' in front;
    this prefix is split off.

    Args:
        file: Path of the log file.

    Yields:
        Pairs (epoch, line); epoch is None if the line has no prefix
        from longrun.py.
    """
    for raw in Path(file).read_text(errors="replace").splitlines():
        m = _LR_PREFIX.match(raw)
        if m:
            yield int(m.group(1)), raw[m.end():].strip()
        else:
            yield None, raw.strip()


def log_lines(directory, prefixes=None):
    """Read all log lines of a measurement directory.

    Searched are <directory>/*.log and, for runs of longrun.py,
    <directory>/raw/*.log (roh/*.log for runs of the German version).

    Args:
        directory: Measurement directory.
        prefixes: Tuple of line beginnings; only matching lines are
            returned. None returns all.

    Yields:
        Triples (board, epoch, line); board is the file name without
        extension (address), epoch as in lines().
    """
    directory = Path(directory)
    files = sorted(directory.glob("*.log"))
    for sub in ("raw", "roh"):
        files += sorted((directory / sub).glob("*.log"))
    for file in files:
        for epoch, line in lines(file):
            if prefixes and not line.startswith(prefixes):
                continue
            yield file.stem, epoch, line


# ------------------------------------------------------------
# Firmware identification (lines "VERSION ...")
# ------------------------------------------------------------

def build_id(f):
    """Firmware identification from the fields of a VERSION line.

    Args:
        f: Fields of the line (fields()).

    Returns:
        Text like 'commit=1ea0af9 mode=workload targets=0x7FFE ...',
        without the address of the board.
    """
    return " ".join(f"{k}={v}" for k, v in f.items() if k != "node")


def versions(directory):
    """Firmware identifications of all boards of a measurement directory.

    For each board the last reported identification applies.

    Args:
        directory: Measurement directory.

    Returns:
        Dict address -> identification (build_id()).
    """
    found = {}
    for _, _, line in log_lines(directory, ("VERSION ",)):
        f = fields(line)
        if "node" in f:
            found[f["node"]] = build_id(f)
    return found


def version_text(directory):
    """Summary of the firmware identifications for an analysis.

    Args:
        directory: Measurement directory.

    Returns:
        List of text lines: the common identification, or per
        identification the boards reporting it, with a warning.
    """
    v = versions(directory)
    if not v:
        return ["Firmware: no VERSION lines (older firmware without identification)"]
    groups = {}
    for a, k in sorted(v.items()):
        groups.setdefault(k, []).append(a)
    if len(groups) == 1:
        k, boards = next(iter(groups.items()))
        missing = sorted(set(ALL) - set(boards))
        line = f"Firmware: {k} ({len(boards)} boards"
        return [line + (f", not reporting: {' '.join(missing)})" if missing else ")")]
    out = ["WARNING: the boards carry different firmware:"]
    for k, boards in groups.items():
        out.append(f"  {k}: {' '.join(boards)}")
    return out
