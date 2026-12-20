#!/usr/bin/env python3
"""Long-run test in workload mode -- to be left running overnight.

    python3 tools/longrun.py [--hours H] [--error-reset N]
                             [--max-epoch MIN] [--max-skew-ms MS]
                             [--targets MASK] [--route R] [--no-rearm]
                             [--fault NODE:extra:N] [--net pio|spi|spi-irq]
                             [--cpuload] [--cycles [calls|passes]] [--curve]
                             [--flash] [--dir DIRECTORY]

Precondition: all 16 boards carry the workload firmware
(-DCUBE_WORKLOAD=ON). --flash builds it and flashes all boards first.

--no-rearm runs it with firmware that rearms its state machines only
after the lead time, not at every slot boundary (CUBE_REARM=OFF): then
it shows whether a fault stays within its slot or carries over into
the following ones (consecutive faulty slots, reset reason "faulty
slots in a row").

--fault NODE:extra:N runs it with firmware in which NODE gives its
output strobe an extra pulse in the middle of every N-th slot
(CUBE_FAULT, transit/fault.h): a deliberate framing fault. The report
then counts per pulse how many slots in a row were faulty -- 0: the
pulse went unnoticed, 1: the fault stayed within its slot, more: it
carried over. With --fault, --error-reset defaults to 3 * N, so that a
fault carrying over is measured instead of being cut off right away.

--net spi runs it on the SPI transport (CUBE_NET=spi, common/net.h)
instead of the PIO links, --net spi-irq on the same with forwarding in
interrupt handlers; the report is the same, so that all can be
compared directly.

--cpuload runs it with the CPU load meter (CUBE_CPULOAD,
common/cpuload.h): every board counts the passes of its main loop in
the send window, in a quiet window and with interrupts off. The report
then has a section "CPU load of core 0" per load level and per node,
and cpuload.csv one line per board and slot.

--curve runs it with the fine level plan for load curves
(CUBE_WL_CURVE, common/workload.h): 194 levels instead of 12, one pass
of the slot plan takes 776 s instead of 48 s. Set --max-epoch to a
whole number of passes plus the lead time (2 passes: 26.1), so that
every level is measured equally often.

--cycles runs it with the cycle accounting (CUBE_CYCLES,
common/cycles.h): every transit node counts and times each interrupt
of core 0 with SysTick and times its transport calls. The raw fields
go into cycles.csv; tools/analyze_cycles.py turns them into tables.
--cycles passes times whole passes of the main loop by kind instead
(CUBE_CYCLES_PASS); tools/analyze_passes.py evaluates that.

What the program does
---------------------

* It records all 16 boards, bound by serial number from
  tools/boards.map, and reconnects after every reset.

* It resets the cube and then lets the workload run endlessly: 24 slots
  per pass (388 with --curve), all load levels, both routings, random processing time
  0..100 us per node.

* Every slot is analyzed right away: source (WLTX), 14 nodes (WLNODE)
  and sink (WLRX) are matched against each other.

* It resets the cube by itself when
    - N slots in a row were faulty (--error-reset, default 2, with
      --fault 3 * N; a single
      error is cleaned up by the rearm at the start of the slot anyway,
      or with --no-rearm by the framing itself -- whether that works is
      a finding in itself),
    - a node delivers no report for six slots (if a port delivers
      nothing at all for 5 s, it is reconnected first),
    - the source is silent,
    - a board restarts unexpectedly or vanishes from USB,
    - the clocks drift apart (--max-skew-ms). Measured is the span of
      the arrival times of the slot reports at the PC across all 16
      boards. It has to stay below the START window of 100 ms,
      otherwise a receiver rearms while sending is already under way.
      Right after the reset the nodes already lag the source by about
      33 ms (their clock only starts after booting), so about 40 ms of
      reserve remain for drift.
    - an epoch is --max-epoch minutes old (precaution against drift).

* It maintains in the measurement directory:
    report.md        EVERYTHING at a glance, rewritten after every
                     slot: overall balance, load levels, nodes, clock
                     drift, resets, faulty slots, events
    events.log       running log of all events
    slots.csv        one line per slot
    cpuload.csv      with --cpuload: one line per board and slot
    cycles.csv       with --cycles: one line per transit node and slot,
                     the raw fields of the cycle accounting
                     (tools/analyze_cycles.py evaluates it)
    raw/XXXX.log     raw lines of every board with epoch and time

Stop with Ctrl+C -- the report is then finalised.
Overnight, best start it with sleep inhibited:

    systemd-inhibit --what=sleep:idle:handle-lid-switch python3 tools/longrun.py
"""

import argparse
import collections
import csv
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
from cubelog import (ROOT, SOURCE, SINK, SLOT_MS, SLOT_SEND_MS,  # noqa: E402
                     SLOT_EPOCH_MS, RESTART, MODE_BANNER, BOOT_BANNER,
                     addr, fields, build_id, const, numbers, serials)

T = list(range(1, 15))

SLOT_S = SLOT_MS / 1000
WINDOW_S = SLOT_SEND_MS / 1000
EPOCH_S = SLOT_EPOCH_MS / 1000

# Windows of the CPU load meter (common/cpuload.h); send = WINDOW_S.
CPU_QUIET_S = const("cpuload.h", "CPULOAD_QUIET_MS") / 1000
CPU_NOIRQ_S = const("cpuload.h", "CPULOAD_NOIRQ_MS") / 1000

# Fields of the cycle accounting in WLNODE (common/cycles.h, transit/mode_workload.c).
CYCLE_FIELDS = ("cyc_clk", "cyc_cal", "cyc_us", "cyc_wrapped", "cyc_rx",
                "cyc_miss", "cyc_inj", "cyc_irq", "cyc_steal", "cyc_nested",
                "cyc_core1", "net_fwd", "net_local", "xip_acc", "xip_hit",
                "cyc_pass", "cyc_pass_w", "cyc_bnd")

# After a reset 15 boards re-enumerate. Disconnects and start messages
# are expected within this window.
EXPECTED_S = EPOCH_S + 4
# For this long after a reset no slot reports are accepted.
IGNORE_S = 3.0
# At the latest then a slot counts as finished, even if reports are missing.
SLOT_DEADLINE_S = 1.5

ERROR_KINDS = [
    ("requests_lost", "requests lost on the way"),
    ("responses_lost", "responses lost on the way"),
    ("dropped", "queue overflowed"),
    ("open", "unanswered at end of slot"),
    ("gaps", "sequence gaps"),
    ("stray", "misdelivered"),
    ("start_missed", "slot start missed"),
]

RESET_KINDS = {
    "start": "start",
    "scheduled": "scheduled (epoch expired)",
    "errors": "faulty slots in a row",
    "node_missing": "node does not report",
    "source_silent": "source does not report",
    "skew": "clock skew too large",
    "usb_lost": "board disconnected from USB",
    "unexpected_restart": "board restarted unexpectedly",
    "source_restart": "source restarted",
}

# Mode banners of the other test modes: the boards do not run the workload.
OTHER_MODES = tuple(b for b in MODE_BANNER
                    if "Workload" not in b and "Lastbetrieb" not in b)


def now():
    """Current time for log and report.

    Returns:
        Text 'YYYY-MM-DD hh:mm:ss'.
    """
    return datetime.now().strftime("%Y-%m-%d %H:%M:%S")


def duration(s):
    """Seconds as a readable duration.

    Args:
        s: Duration in seconds.

    Returns:
        Text like '7 h 12 min' or '3 min 05 s'.
    """
    s = int(s)
    return f"{s // 3600} h {s % 3600 // 60:02d} min" if s >= 3600 else \
        f"{s // 60} min {s % 60:02d} s"


# ------------------------------------------------------------
# One board
# ------------------------------------------------------------

class Board:
    """One board: USB console, raw log and state for the watchdogs."""
    def __init__(self, address, ser, raw_dir):
        """Create the board; the console is only opened by open().

        Args:
            address: Address like '0110'.
            ser: Flash serial number.
            raw_dir: Directory for the raw log <address>.log.
        """
        self.addr, self.ser = address, ser
        self.fd = None
        self.buf = b""
        self.last_data = 0.0
        self.opened = 0.0
        self.raw = open(raw_dir / f"{address}.log", "a", buffering=1)
        self.missing_in_row = 0
        self.missing_resets = 0
        self.failed = False
        self.skew = None             # s, slot report relative to the source
        self.drift = []              # (t_source, skew) of this epoch
        self.ppm = None
        self.ppm_all = []

    def path(self):
        """Device link of the console.

        Returns:
            Path under /dev/serial/by-id/, or None if the board is not on
            USB.
        """
        return firmware.tty(self.ser)

    def open(self):
        """Open the console and switch it to raw mode.

        Returns:
            True if the console is open.
        """
        p = self.path()
        if not p:
            return False
        try:
            fd = os.open(p, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError:
            return False
        try:
            # Switch to raw right away and discard everything buffered: in
            # normal mode the PC would echo received characters back. The
            # nodes do not read their console -- the echo would stay stuck
            # in the output buffer and make the next close() or open()
            # block for seconds (observed at 0011).
            tty.setraw(fd, termios.TCSANOW)
            termios.tcflush(fd, termios.TCIOFLUSH)
        except (termios.error, OSError):
            os.close(fd)
            return False
        self.fd, self.buf = fd, b""
        self.last_data = time.monotonic()
        self.opened = time.monotonic()
        return True

    def close(self):
        """Close the console; unsent output is discarded."""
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

    def send(self, data):
        """Send bytes to the board (e.g. 'r' to the source).

        Args:
            data: Bytes.

        Returns:
            True if they were written.
        """
        if self.fd is None:
            return False
        try:
            os.write(self.fd, data)
            return True
        except OSError:
            return False


# ------------------------------------------------------------
# The long-run test
# ------------------------------------------------------------

class LongRun:
    """The long-run test: reads all boards, analyzes slots, resets."""
    def __init__(self, args):
        """Create the measurement directory, boards and balance.

        Args:
            args: Command line arguments (argparse.Namespace).
        """
        self.args = args
        self.dir = Path(args.dir)
        (self.dir / "raw").mkdir(parents=True, exist_ok=True)

        self.boards = {a: Board(a, ser, self.dir / "raw")
                       for a, ser in serials().items()}
        if SOURCE not in self.boards or SINK not in self.boards:
            sys.exit("boards.map without source or sink")

        self.sel = selectors.DefaultSelector()
        self.running = True
        self.end_reason = ""
        self.start_wall = now()
        self.start = time.monotonic()

        # Epochs: the stretch between two resets.
        self.epoch = 0
        self.reset_time = -1e9
        self.awaiting_start = False
        self.epoch_start = None
        self.last_wltx = None
        self.source_reboots = 0
        self.r_resend = None         # time at which 'r' is sent again
        self.source_was_gone = False
        self.wltx_ever_seen = False
        self.silent_resets_without_wltx = 0
        self.epochs = []             # summary per epoch
        self.ep = None

        self.pending = {}
        self.done = set()            # finished slots of this epoch
        self.errors_in_row = 0
        self.config = {}
        self.versions = {}           # address -> firmware identification (VERSION)
        self.versions_reported = False

        # Balance
        self.n_slots = self.n_ok = self.n_error = self.n_incomplete = 0
        self.n_self_healed = 0
        self.prev_error = False
        self.transactions = 0
        self.requests = 0
        self.errors = collections.Counter()
        self.resets = collections.Counter()
        self.reset_list = collections.deque(maxlen=30)
        self.max_wait = self.max_queue = self.max_backlog = 0
        self.span = None
        self.max_span = 0.0
        self.levels = collections.defaultdict(list)       # (route, offered) -> [responses/s]
        self.level_errors = collections.Counter()
        self.nodes = {addr(x): collections.Counter() for x in T + [15]}
        self.node_wait = collections.Counter()
        self.node_queue = collections.Counter()
        self.error_slots = collections.deque(maxlen=20)
        self.events = collections.deque(maxlen=40)

        # CPU load meter (--cpuload): (route, offered) -> address -> [load]
        self.cpu = collections.defaultdict(lambda: collections.defaultdict(list))
        self.cpu_irq = collections.defaultdict(list)      # address -> [irq share]
        self.cpu_file = self.cpu_csv = None
        if args.cpuload:
            self.cpu_file = open(self.dir / "cpuload.csv", "a", newline="")
            self.cpu_csv = csv.writer(self.cpu_file)
            if self.cpu_file.tell() == 0:
                self.cpu_csv.writerow(
                    ["time", "epoch", "pass", "slot", "route", "offered",
                     "board", "loops_send", "loops_quiet", "loops_noirq",
                     "load", "irq_idle"])

        # Cycle accounting (--cycles): raw fields per transit node and slot.
        self.cyc_file = self.cyc_csv = None
        if args.cycles:
            self.cyc_file = open(self.dir / "cycles.csv", "a", newline="")
            self.cyc_csv = csv.writer(self.cyc_file)
            if self.cyc_file.tell() == 0:
                self.cyc_csv.writerow(
                    ["time", "epoch", "pass", "slot", "route", "offered",
                     "status", "board", "requests", "responses"]
                    + list(CYCLE_FIELDS))

        # Fault injection (--fault): pulses, and per pulse the number of
        # faulty slots in a row from the pulse on ("chain").
        self.fault_node = args.fault.split(":")[0] if args.fault else None
        self.n_pulses = self.n_pulses_idle = 0
        self.n_pulses_ready = None   # pulses with a ready receiver; None = not reported
        self.chain = None            # length of the open chain, None = none open
        self.chains = collections.Counter()       # length -> count
        self.chains_cut = collections.Counter()   # cut off by pulse or reset
        self.n_spontaneous = 0       # faulty slots outside a chain
        self.last_report = 0

        self.event_log = open(self.dir / "events.log", "a", buffering=1)
        self.csv_file = open(self.dir / "slots.csv", "a", newline="")
        self.csv = csv.writer(self.csv_file)
        if self.csv_file.tell() == 0:
            self.csv.writerow(
                ["time", "epoch", "pass", "slot", "route", "offered",
                 "status", "sent", "responses", "responses_s"]
                + [k for k, _ in ERROR_KINDS]
                + ["wait_max_us", "queue_max", "backlog_us",
                   "skew_span_ms", "missing", "first_error", "fault"])

    # ---------------- Events ----------------

    def event(self, text):
        """Log an event: events.log, report and console.

        Args:
            text: Description.
        """
        z = f"{now()}  [epoch {self.epoch}]  {text}"
        self.event_log.write(z + "\n")
        self.events.append(z)
        print(z, flush=True)

    # ---------------- Devices ----------------

    def check_devices(self):
        """Open boards that are not connected as soon as they appear on USB.

        If the source comes back after a disconnect, a reset is caught up
        on -- whether it restarted is unknown.
        """
        for b in self.boards.values():
            if b.fd is None and b.open():
                self.sel.register(b.fd, selectors.EVENT_READ, b)
                if b.addr == SOURCE and self.source_was_gone:
                    # The source was gone. Whether it restarted, we do
                    # not know -- a reset makes things clear.
                    self.source_was_gone = False
                    self.r_resend = time.monotonic() + 3

    def lost(self, b):
        """A board has vanished from USB.

        Outside the expected window after a reset this triggers a cube
        reset.

        Args:
            b: The board.
        """
        self.sel.unregister(b.fd)
        b.close()
        since_reset = time.monotonic() - self.reset_time
        if b.addr == SOURCE:
            self.source_was_gone = True
            self.event("source disconnected from USB")
            return
        if since_reset > EXPECTED_S:
            self.event(f"node {b.addr} disconnected from USB")
            self.reset(f"node {b.addr} disconnected from USB", "usb_lost")

    def read(self, b, t):
        """Read the available data of a board and split it into lines.

        Args:
            b: The board.
            t: Arrival time (time.monotonic()) for all lines read.
        """
        try:
            data = os.read(b.fd, 65536)
        except BlockingIOError:
            return
        except OSError:
            data = b""
        if not data:
            self.lost(b)
            return
        b.last_data = t
        b.buf += data
        *lines, b.buf = b.buf.split(b"\n")
        for raw in lines:
            z = raw.decode(errors="replace").strip()
            if z:
                b.raw.write(f"E{self.epoch} {now()} {z}\n")
                self.line(b, z, t)

    # ---------------- Lines ----------------

    def line(self, b, z, t):
        """Process one log line.

        Recognises restart markers and start messages, checks the
        firmware against --targets and --route and sorts slot reports in
        by slot.

        Args:
            b: The board the line came from.
            z: The line.
            t: Arrival time.
        """
        since_reset = t - self.reset_time

        if z.startswith("VERSION "):
            self.version(b, fields(z))
            return

        if z.startswith(OTHER_MODES + ("BENCH", "NT")):
            self.stop("board {} does not run the workload ({}). "
                      "Start again with --flash.".format(b.addr, z[:40]))
            return

        if b.addr == SOURCE and z.startswith(RESTART):
            if self.awaiting_start:
                self.epoch_confirmed(t)
            else:
                self.new_epoch("source restarted by itself", "source_restart", t)
                self.epoch_confirmed(t)
            return

        if z.startswith(BOOT_BANNER):
            # Shortly after opening the port a start message is not a
            # crash: it stems from the last reset and only arrived late
            # because the port was busy (observed at 0010, 13 s after the
            # reset). A real crash shows up earlier, because the board
            # vanishes from USB in the process (lost()).
            if t - b.opened < 3.0:
                return
            if since_reset > EXPECTED_S:
                if b.addr == SOURCE:
                    self.event("source restarted unexpectedly")
                    self.new_epoch("source restarted unexpectedly",
                                   "source_restart", t)
                else:
                    self.reset(f"node {b.addr} restarted unexpectedly",
                               "unexpected_restart")
            return

        if not z.startswith(("WLTX ", "WLNODE ", "WLRX ")):
            return

        f = fields(z)
        try:
            key = (self.epoch, int(f["pass"]), int(f["slot"]))
        except (KeyError, ValueError):
            return

        if z.startswith("WLTX "):
            who = SOURCE
            if self.awaiting_start and key[1] == 0 and key[2] <= 1 and \
                    since_reset > IGNORE_S:
                # Start message missed, but the source counts afresh.
                self.epoch_confirmed(t)
            self.last_wltx = t
            self.wltx_ever_seen = True
            self.silent_resets_without_wltx = 0
            if not self.config:
                self.config = {"rot": f.get("rot"), "targets": f.get("target_mask")}
                want = int(self.args.targets, 16)
                if int(f.get("target_mask", "0"), 16) != want:
                    self.stop(f"firmware has targets {f.get('target_mask')}, "
                              f"expected {want:04x} -- start again with --flash")
                    return
            if self.args.route != "both" and f.get("route") != self.args.route:
                self.stop(f"firmware runs routing {f.get('route')}, expected "
                          f"{self.args.route} -- start again with --flash")
                return
        elif z.startswith("WLRX "):
            who = SINK
        else:
            who = f.get("node", "?")

        if who != b.addr:
            self.event(f"board {b.addr} reports as {who} -- "
                       f"wrong firmware?")
            return

        if self.awaiting_start or since_reset < IGNORE_S:
            return
        if key in self.done:
            return      # straggler for a slot already analyzed

        e = self.pending.setdefault(key, {"t0": t, "parts": {}})
        e["parts"][who] = (f, t)

    # ---------------- Resets ----------------

    def version(self, b, f):
        """Record a board's firmware identification and compare it.

        If a board reports a different identification than the others,
        that is logged as an event. If its rearm setting does not match
        --no-rearm, its fault injection --fault, or its transport --net,
        the test ends.

        Args:
            b: The board.
            f: Fields of the VERSION line.
        """
        no_rearm = f.get("rearm") == "off"
        if no_rearm != self.args.no_rearm:
            self.stop(f"board {b.addr} rearms "
                      f"{'only after the lead time' if no_rearm else 'every slot'}, "
                      f"expected {'only after the lead time' if self.args.no_rearm else 'every slot'}"
                      f" -- start again with --flash")
            return
        if f.get("net", "pio") != self.args.net:
            self.stop(f"board {b.addr} has transport '{f.get('net', 'pio')}', "
                      f"expected '{self.args.net}' -- start again with --flash")
            return
        want = {None: None, "calls": "on", "passes": "pass"}[self.args.cycles]
        if f.get("cycles") != want:
            self.stop(f"board {b.addr} has cycle accounting "
                      f"'{f.get('cycles', 'off')}', expected '{want or 'off'}'"
                      f" (--cycles {self.args.cycles or 'not given'})"
                      f" -- start again with --flash")
            return
        if (f.get("levels") == "curve") != self.args.curve:
            self.stop(f"board {b.addr} has the "
                      f"{'curve' if f.get('levels') == 'curve' else 'default'}"
                      f" level plan, expected "
                      f"{'with' if self.args.curve else 'without'} --curve"
                      f" -- start again with --flash")
            return
        if (f.get("cpuload") == "on") != self.args.cpuload:
            self.stop(f"board {b.addr} "
                      f"{'measures' if f.get('cpuload') == 'on' else 'does not measure'}"
                      f" the CPU load, expected "
                      f"{'with' if self.args.cpuload else 'without'} --cpuload"
                      f" -- start again with --flash")
            return
        if f.get("fault", "") != self.args.fault:
            self.stop(f"board {b.addr} has fault injection "
                      f"'{f.get('fault', '')}', expected '{self.args.fault}'"
                      f" -- start again with --flash")
            return
        new = build_id(f)
        old = self.versions.get(b.addr)
        self.versions[b.addr] = new
        others = {k for a, k in self.versions.items() if a != b.addr}
        if old is None and not self.versions_reported:
            self.versions_reported = True
            self.event(f"firmware: {new}")
        if others and new not in others:
            self.event(f"WARNING: board {b.addr} carries different firmware: {new}")
        elif old is not None and old != new:
            self.event(f"board {b.addr} reports new firmware: {new}")

    def new_epoch(self, reason, kind, t):
        """Begin a new epoch: reset the bookkeeping, record the reset.

        Args:
            reason: Text for log and report.
            kind: Key from RESET_KINDS.
            t: Point in time (time.monotonic()).
        """
        self.close_epoch(reason)
        self.close_chain(cut=True)
        self.resets[kind] += 1
        self.reset_list.append((now(), self.epoch, reason))
        self.epoch += 1
        self.reset_time = t
        self.awaiting_start = True
        self.pending.clear()
        self.done.clear()
        self.errors_in_row = 0
        self.prev_error = False
        for b in self.boards.values():
            b.drift = []
            b.missing_in_row = 0
        self.event(f"RESET -> epoch {self.epoch}: {reason}")

    def reset(self, reason, kind):
        """Reset the cube ('r' to the source).

        If a reset is already under way, nothing happens. If the source
        cannot be reached, it is restarted with picotool.

        Args:
            reason: Text for log and report.
            kind: Key from RESET_KINDS.
        """
        t = time.monotonic()
        if self.awaiting_start and t - self.reset_time < EXPECTED_S + 5:
            return      # already under way
        self.new_epoch(reason, kind, t)
        if not self.boards[SOURCE].send(b"r"):
            self.event("source not reachable -- restart with picotool")
            self.restart_source()

    def restart_source(self):
        """Restart the source with picotool.

        After the restart it resets the cube by itself; because the
        message about it can get lost, an 'r' is sent again after
        reconnecting.
        """
        self.source_reboots += 1
        tool = firmware.picotool()
        if not tool:
            self.event("picotool not installed -- source not restarted")
            return
        try:
            subprocess.run([tool, "reboot", "-f", "--ser",
                            self.boards[SOURCE].ser],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           timeout=20)
        except (OSError, subprocess.TimeoutExpired) as e:
            self.event(f"picotool failed ({e}) -- source not restarted")
            return
        # After the restart the source resets the cube by itself, but we
        # may miss the message about it. That is why an 'r' is sent again
        # after reconnecting.
        self.reset_time = time.monotonic()

    def epoch_confirmed(self, t):
        """The source has confirmed the reset: the epoch is running.

        Args:
            t: Point in time of the confirmation.
        """
        self.awaiting_start = False
        self.epoch_start = t
        self.last_wltx = t + EPOCH_S
        self.ep = {"no": self.epoch, "start": now(), "t": t,
                   "slots": 0, "errors": 0}
        self.event(f"epoch {self.epoch} running")

    def close_epoch(self, reason):
        """Close the running epoch and record its drift.

        Args:
            reason: Why it ends.
        """
        if self.ep:
            self.ep["duration"] = time.monotonic() - self.ep["t"]
            self.ep["end"] = reason
            for b in self.boards.values():
                p = drift_ppm(b.drift)
                if p is not None:
                    b.ppm = p
                    b.ppm_all.append(p)
            self.epochs.append(self.ep)
            self.ep = None

    def watchdog(self, t):
        """Time-driven checks, once per loop iteration.

        Catches up on resets, restarts a mute source, reconnects mute
        ports, detects a silent source and ends epochs after
        --max-epoch.

        Args:
            t: Now (time.monotonic()).
        """
        if self.r_resend is not None and t >= self.r_resend:
            self.r_resend = None
            if self.awaiting_start:
                self.boards[SOURCE].send(b"r")
                self.reset_time = t
            else:
                self.reset("source reconnected", "source_restart")
            return

        if self.awaiting_start:
            if t - self.reset_time > 15:
                if self.source_reboots >= 5:
                    self.stop("source does not start any more -- aborting")
                    return
                self.event("source does not confirm the reset -- "
                           "restart with picotool")
                self.restart_source()
            return

        self.source_reboots = 0

        # An open but mute port is often a dead connection (observed at
        # 0011 during testing: port open, board working in the network,
        # nothing arriving at the PC). Reconnect first, then judge.
        if t - self.reset_time > EXPECTED_S:
            for b in self.boards.values():
                if b.fd is not None and t - b.last_data > 2.5 * SLOT_S:
                    self.event(f"board {b.addr} has delivered nothing for "
                               f"{t - b.last_data:.0f} s -- "
                               f"reconnecting")
                    self.sel.unregister(b.fd)
                    b.close()

        if self.last_wltx is not None and t - self.last_wltx > 4 * SLOT_S:
            if not self.wltx_ever_seen:
                self.silent_resets_without_wltx += 1
                if self.silent_resets_without_wltx >= 3:
                    self.stop("source delivers no WLTX reports -- is the "
                              "workload firmware running? (--flash)")
                    return
            self.reset("source does not report", "source_silent")
            return

        if t - self.epoch_start > self.args.max_epoch * 60:
            self.reset(f"epoch ended after {self.args.max_epoch} min",
                       "scheduled")

    # ---------------- Slots ----------------

    def finish_slots(self, t):
        """Analyze slots whose reports are complete or whose deadline has passed.

        Args:
            t: Now (time.monotonic()).
        """
        for key in sorted(self.pending):
            e = self.pending[key]
            if len(e["parts"]) == len(self.boards) or t - e["t0"] > SLOT_DEADLINE_S:
                del self.pending[key]
                self.done.add(key)
                self.slot(key, e["parts"])
                if self.awaiting_start:
                    break

    def slot(self, key, parts):
        """Analyze one slot: match source, nodes and sink.

        Keeps the balance, writes the line to slots.csv, measures the
        clock skew and decides about a reset (after_slot()).

        Args:
            key: (epoch, pass, slot).
            parts: Dict address -> (fields of the report, arrival time).
        """
        q = parts.get(SOURCE, (None,))[0]
        s = parts.get(SINK, (None,))[0]
        missing = sorted(a for a in self.boards if a not in parts)

        # Missing reports per board
        for a, b in self.boards.items():
            if a in parts:
                if b.failed:
                    self.event(f"node {a} reports again")
                b.missing_in_row = b.missing_resets = 0
                b.failed = False
            else:
                b.missing_in_row += 1
                if a in self.nodes:
                    self.nodes[a]["missing"] += 1

        # Clock skew from the arrival times
        span = None
        if q is not None:
            ts = parts[SOURCE][1]
            offs = [0.0]
            for a, (_, tb) in parts.items():
                b = self.boards[a]
                b.skew = tb - ts
                b.drift.append((ts, b.skew))
                if len(b.drift) > 3000:
                    del b.drift[:1000]
                offs.append(b.skew)
            span = max(offs) - min(offs)
            self.span = span
            self.max_span = max(self.max_span, span)

        if q is None or s is None:
            self.n_incomplete += 1
            self.csv.writerow([now(), *key, "", "", "incomplete"]
                              + [""] * (6 + len(ERROR_KINDS))
                              + ["" if span is None else round(span * 1000, 1),
                                 " ".join(missing), ""])
            self.csv_file.flush()
            self.after_slot(missing, span, faulty=False)
            return

        Q, S = numbers(q["targets"]), numbers(s["responses"])
        gaS, fiS = numbers(s["gaps"]), numbers(s["first"])
        fe = collections.Counter()
        involved = set()
        first_errors = []

        for i, x in enumerate(T):
            a = addr(x)
            if gaS[i]:
                fe["gaps"] += gaS[i]
                involved.add(a)
            if S[i] and fiS[i] != 0:
                fe["start_missed"] += 1
                involved.add(a)
            if a not in parts:
                continue
            n = parts[a][0]
            R, A = int(n["requests"]), int(n["responses"])
            k = self.nodes[a]
            k["requests"] += R
            k["responses"] += A
            self.node_wait[a] = max(self.node_wait[a], int(n["wait_max"]))
            self.node_queue[a] = max(self.node_queue[a], int(n["queue_max"]))
            single = {
                "requests_lost": abs(Q[i] - R),
                "responses_lost": abs(A - S[i]),
                "dropped": int(n["dropped"]),
                "open": int(n["open"]),
                "gaps": int(n["gaps"]),
                "stray": int(n["stray"]),
                "start_missed": int(R > 0 and int(n["first"]) != 0),
            }
            for kind, v in single.items():
                if v:
                    fe[kind] += v
                    k[kind] += v
                    involved.add(a)
            ef = int(n.get("first_error_us", -1))
            if ef >= 0:
                first_errors.append(
                    (ef, f"{a}@{ef / 1000:.3f}ms word={n.get('word')} "
                         f"pc={n.get('pc_error')} targets={n.get('stray_targets')}"))

        if int(s["stray"]):
            fe["stray"] += int(s["stray"])
        ef = int(s.get("first_error_us", -1))
        if ef >= 0:
            first_errors.append((ef, f"1111@{ef / 1000:.3f}ms "
                                     f"targets={s.get('stray_targets')}"))
        first_errors.sort()

        faulty = any(fe.values())
        route, offered = q["route"], int(q["offered"])
        wait = max((int(parts[addr(x)][0]["wait_max"]) for x in T
                    if addr(x) in parts), default=0)
        queue = max((int(parts[addr(x)][0]["queue_max"]) for x in T
                     if addr(x) in parts), default=0)
        backlog = int(q["backlog_us"])
        total = int(s["total"])

        self.n_slots += 1
        self.transactions += total
        self.requests += int(q["sent"])
        self.max_wait = max(self.max_wait, wait)
        self.max_queue = max(self.max_queue, queue)
        self.max_backlog = max(self.max_backlog, backlog)
        self.levels[(route, offered)].append(total / WINDOW_S)
        if self.ep:
            self.ep["slots"] += 1

        if faulty:
            self.n_error += 1
            self.errors.update(fe)
            self.level_errors[(route, offered)] += 1
            for a in involved:
                self.nodes[a]["error_slots"] += 1
            if self.ep:
                self.ep["errors"] += 1
            kinds = ", ".join(f"{k}={v}" for k, v in fe.items() if v)
            o_txt = str(offered) if offered else "max"
            self.error_slots.append(
                f"{now()}  E{key[0]} P{key[1]} S{key[2]:>2}  {route:<12} "
                f"{o_txt:>6}/s  {kinds}"
                + (f"\n    first: " + "; ".join(x for _, x in first_errors[:4])
                   if first_errors else ""))
            self.event(f"faulty slot P{key[1]} S{key[2]} ({route}, "
                       f"{o_txt}/s): {kinds}"
                       + (f" | first {first_errors[0][1]}" if first_errors else ""))
        else:
            self.n_ok += 1
            if self.prev_error:
                self.n_self_healed += 1

        pulse = self.fault_slot(parts, faulty)
        self.cpu_slot(key, route, offered, parts)
        self.cycles_slot(key, route, offered, parts, faulty)

        self.csv.writerow(
            [now(), *key, route, offered,
             "error" if faulty else "ok", q["sent"], total,
             round(total / WINDOW_S)]
            + [fe[k] for k, _ in ERROR_KINDS]
            + [wait, queue, backlog,
               "" if span is None else round(span * 1000, 1),
               " ".join(missing),
               first_errors[0][1] if first_errors else "",
               "" if pulse is None else pulse])
        self.csv_file.flush()

        self.after_slot(missing, span, faulty)

    def cpu_slot(self, key, route, offered, parts):
        """Record the CPU load of every board for one slot (--cpuload).

        load = 1 - rate in the send window / rate in the quiet window,
        irq_idle = 1 - rate in the quiet window / rate with interrupts
        off (common/cpuload.h).

        Args:
            key: (epoch, pass, slot).
            route: Routing of the slot.
            offered: Offered load in requests/s, 0 = max.
            parts: Dict address -> (fields of the report, arrival time).
        """
        if not self.args.cpuload:
            return
        for a, (f, _) in sorted(parts.items()):
            try:
                ns, nq, ni = (int(f[k]) for k in
                              ("loops_send", "loops_quiet", "loops_noirq"))
            except (KeyError, ValueError):
                continue
            if not (ns and nq and ni):
                continue
            rs, rq, ri = ns / WINDOW_S, nq / CPU_QUIET_S, ni / CPU_NOIRQ_S
            load, irq = 1 - rs / rq, 1 - rq / ri
            self.cpu[(route, offered)][a].append(load)
            self.cpu_irq[a].append(irq)
            self.cpu_csv.writerow([now(), *key, route, offered, a, ns, nq, ni,
                                   round(load, 5), round(irq, 5)])
        self.cpu_file.flush()

    def cycles_slot(self, key, route, offered, parts, faulty):
        """Record the cycle accounting of every transit node (--cycles).

        Only the raw fields; tools/analyze_cycles.py evaluates cycles.csv.

        Args:
            key: (epoch, pass, slot).
            route: Routing of the slot.
            offered: Offered load in requests/s, 0 = max.
            parts: Dict address -> (fields of the report, arrival time).
            faulty: True if the slot had errors.
        """
        if not self.args.cycles:
            return
        for a, (f, _) in sorted(parts.items()):
            if a in (SOURCE, SINK) or "cyc_irq" not in f:
                continue
            self.cyc_csv.writerow(
                [now(), *key, route, offered, "error" if faulty else "ok", a,
                 f.get("requests", ""), f.get("responses", "")]
                + [f.get(k, "") for k in CYCLE_FIELDS])
        self.cyc_file.flush()

    def cpu_report(self, w):
        """Write the section "CPU load of core 0" into the report.

        Args:
            w: Function that appends one line to the report.
        """
        if not self.cpu:
            return
        transit = [addr(x) for x in T]
        med, pct = median_or_none, percent

        w("## CPU load of core 0\n")
        w("Share of core 0 that the network takes away from an idle main "
          "loop: 1 - passes/s in the send window / passes/s in the quiet "
          "window of the same slot (common/cpuload.h). Median over the "
          "slots of a level; transit = mean over the 14 nodes, max = the "
          "busiest node. Interrupts (USB, timer) are in both windows and "
          "cancel out.\n")
        w("| route | offered/s | source | transit mean | transit max | sink |")
        w("|---|---:|---:|---:|---:|---:|")
        for (route, off) in sorted(self.cpu, key=lambda k: (k[0], k[1] or 10**9)):
            per = self.cpu[(route, off)]
            meds = {a: med(v) for a, v in per.items()}
            tr = [meds[a] for a in transit if meds.get(a) is not None]
            top = max(((meds[a], a) for a in transit if meds.get(a) is not None),
                      default=None)
            w(f"| {route} | {off if off else 'max'} | {pct(meds.get(SOURCE))} | "
              f"{pct(sum(tr) / len(tr) if tr else None)} | "
              + (f"{pct(top[0])} ({top[1]})" if top else "")
              + f" | {pct(meds.get(SINK))} |")
        w("")
        w("Per board: load at the highest offered level and at max, and the "
          "share of interrupts at idle (1 - quiet / interrupts off).\n")
        offs = sorted({off for _, off in self.cpu if off})
        top_off = offs[-1] if offs else None
        cols = [(r, o) for r in ("balanced", "e-cube") for o in (top_off, 0)
                if (r, o) in self.cpu]
        w("| board | " + " | ".join(f"{r} {o if o else 'max'}" for r, o in cols)
          + " | interrupts at idle |")
        w("|---|" + "---:|" * (len(cols) + 1))
        for a in [SOURCE] + transit + [SINK]:
            if a not in self.cpu_irq:
                continue
            w(f"| {a} | " + " | ".join(pct(med(self.cpu[c].get(a, [])))
                                      for c in cols)
              + f" | {pct(med(self.cpu_irq[a]))} |")
        w("")

    def fault_slot(self, parts, faulty):
        """Account a slot for the fault injection (--fault).

        A slot in which the injecting node reports a pulse opens a new
        chain; every faulty slot right after it extends the chain, the
        first error-free one closes it. Faulty slots outside a chain
        count as spontaneous.

        Args:
            parts: Dict address -> (fields of the report, arrival time).
            faulty: Did the slot have errors?

        Returns:
            The SELECT lines at the pulse as text (e.g. '0x2', '0x0' =
            no packet under way), with ' ready' if the selected receiver
            was waiting for a strobe -- or None without a pulse in this
            slot.
        """
        if not self.fault_node:
            return None
        n = parts.get(self.fault_node, (None,))[0]
        if n is not None and int(n.get("fault", 0)) > 0:
            self.close_chain(cut=True)
            self.n_pulses += 1
            sel = int(n.get("fault_sel", "0"), 16)
            if sel == 0:
                self.n_pulses_idle += 1
            ready = n.get("fault_ready")
            if ready is not None:
                self.n_pulses_ready = (self.n_pulses_ready or 0) + int(ready)
            self.chain = 1 if faulty else 0
            if not faulty:
                self.close_chain()
            return f"0x{sel:x}" + (" ready" if ready == "1" else "")
        if self.chain is not None:
            if faulty:
                self.chain += 1
            else:
                self.close_chain()
        elif faulty:
            self.n_spontaneous += 1
        return None

    def close_chain(self, cut=False):
        """Close the open fault chain, if there is one, and count it.

        Args:
            cut: The chain ends without an error-free slot -- by the next
                pulse or a reset; it is counted separately.
        """
        if self.chain is None:
            return
        if cut:
            self.chains_cut[self.chain] += 1
        else:
            self.chains[self.chain] += 1
        self.chain = None

    def after_slot(self, missing, span, faulty):
        """Decide after every slot whether to reset.

        Args:
            missing: Addresses without a report in this slot.
            span: Span of the arrival times in s, or None.
            faulty: Did the slot have errors?
        """
        self.prev_error = faulty
        self.errors_in_row = self.errors_in_row + 1 if faulty else 0

        if self.errors_in_row >= self.args.error_reset:
            self.reset(f"{self.errors_in_row} faulty slot(s) in a row", "errors")
            return

        if span is not None and span * 1000 > self.args.max_skew_ms:
            self.reset(f"clock skew {span * 1000:.0f} ms", "skew")
            return

        for a in missing:
            b = self.boards[a]
            if b.missing_in_row < 6 or b.failed:
                continue
            if b.missing_resets < 2:
                b.missing_resets += 1
                self.reset(f"node {a} has not reported for 6 slots", "node_missing")
                return
            b.failed = True
            self.event(f"node {a} stays mute after 2 resets -- "
                       f"counted as failed, measurement continues without it")

    # ---------------- Report ----------------

    def report(self):
        """Rewrite report.md (atomically through a temporary file)."""
        t = time.monotonic()
        L = []
        w = L.append
        status = "running" if self.running else f"finished ({self.end_reason})"
        w("# Long-run test, workload\n")
        w(f"- **Status:** {status}")
        w(f"- **Start:** {self.start_wall}, **last update:** {now()}")
        w(f"- **Run time:** {duration(t - self.start)}")
        w(f"- **Epoch:** {self.epoch}"
          + (f", running for {duration(t - self.epoch_start)}"
             if self.epoch_start and not self.awaiting_start else " (reset under way)"))
        if self.span is not None:
            w(f"- **Clock skew (span of all boards):** currently "
              f"{self.span * 1000:.1f} ms, at most {self.max_span * 1000:.1f} ms, "
              f"limit {self.args.max_skew_ms:.0f} ms")
        ids = sorted(set(self.versions.values()))
        if len(ids) == 1:
            w(f"- **Firmware:** {ids[0]} ({len(self.versions)} boards)")
        elif ids:
            w("- **Firmware: WARNING, different versions:** " + "; ".join(
                f"{k}: " + " ".join(sorted(a for a, v in self.versions.items()
                                           if v == k)) for k in ids))
        w(f"- **Firmware (from WLTX):** rotation {self.config.get('rot', '?')}, "
          f"targets {self.config.get('targets', '?')}")
        targets = int(self.args.targets, 16)
        w(f"- **Targets:** {targets:04x} = "
          + ", ".join(addr(x) for x in T if targets >> x & 1)
          + f"; **routing:** {self.args.route}")
        w(f"- **Settings:** reset after {self.args.error_reset} faulty slot(s) "
          f"in a row, epoch at most {self.args.max_epoch} min, "
          f"clock skew at most {self.args.max_skew_ms} ms, "
          f"measurement window {WINDOW_S * 1000:.0f} ms per slot, "
          f"rearm {'only after the lead time' if self.args.no_rearm else 'every slot'}"
          + (f", fault injection {self.args.fault}" if self.args.fault else "")
          + f", transport {self.args.net}"
          + (", CPU load meter" if self.args.cpuload else "")
          + (", level plan for load curves" if self.args.curve else "")
          + ({"calls": ", cycle accounting",
              "passes": ", cycle accounting per pass"}.get(self.args.cycles, "")))
        w("")

        w("## Overall balance\n")
        w("| | |")
        w("|---|---:|")
        pct = 100 * self.n_ok / self.n_slots if self.n_slots else 0
        w(f"| slots analyzed | {self.n_slots} |")
        w(f"| of which error-free | {self.n_ok} ({pct:.3f} %) |")
        w(f"| faulty | {self.n_error} |")
        w(f"| error-free right after a faulty slot (self-healing) | "
          f"{self.n_self_healed} |")
        w(f"| incomplete (source or sink missing) | {self.n_incomplete} |")
        w(f"| requests sent | {self.requests:,} |")
        w(f"| transactions completed | {self.transactions:,} |")
        for k, name in ERROR_KINDS:
            w(f"| {name} | {self.errors[k]} |")
        w(f"| longest waiting time of a response | {self.max_wait} us |")
        w(f"| longest queue | {self.max_queue} |")
        w(f"| largest backlog of the source (normal under overload) | "
          f"{self.max_backlog} us |")
        w(f"| resets in total | {sum(self.resets.values())} |")
        w("")

        if self.args.fault:
            node, _, every = self.args.fault.split(":")
            w("## Fault injection\n")
            w(f"Node {node} gives its output strobe an extra pulse in every "
              f"{every}th slot. Chain = faulty slots in a row from the pulse "
              f"on: 0 = pulse unnoticed, 1 = fault stayed within its slot, "
              f"more = carried over into the following slots.\n")
            w("| | |")
            w("|---|---:|")
            w(f"| pulses | {self.n_pulses} |")
            if self.n_pulses_ready is not None:
                w(f"| of which with the receiver waiting for a strobe "
                  f"(SELECT and READY) | {self.n_pulses_ready} |")
            w(f"| of which with no packet under way (SELECT = 0) | "
              f"{self.n_pulses_idle} |")
            for n in sorted(set(self.chains) | set(self.chains_cut)):
                label = {0: "chain 0 (unnoticed)",
                         1: "chain 1 (only the slot of the pulse)"}.get(
                             n, f"chain {n} (carried over into {n - 1} more)")
                if self.chains[n]:
                    w(f"| {label} | {self.chains[n]} |")
                if self.chains_cut[n]:
                    w(f"| {label}, still faulty at the next pulse or reset | "
                      f"{self.chains_cut[n]} |")
            if self.chain is not None:
                w(f"| chain still open | {self.chain} slot(s) |")
            w(f"| faulty slots outside a chain (spontaneous) | "
              f"{self.n_spontaneous} |")
            w("")

        w("## Resets by reason\n")
        w("| reason | count |")
        w("|---|---:|")
        for kind, name in RESET_KINDS.items():
            if self.resets[kind]:
                w(f"| {name} | {self.resets[kind]} |")
        w("")

        w("## Load levels\n")
        w("| route | offered/s | slots | faulty | responses/s median | maximum |")
        w("|---|---:|---:|---:|---:|---:|")
        for (route, off) in sorted(self.levels, key=lambda k: (k[0], k[1] or 10**9)):
            v = self.levels[(route, off)]
            w(f"| {route} | {off if off else 'max'} | {len(v)} | "
              f"{self.level_errors[(route, off)]} | {statistics.median(v):,.0f} | "
              f"{max(v):,.0f} |")
        w("")

        self.cpu_report(w)

        w("## Nodes\n")
        w("Skew = arrival of the slot report relative to the source (includes "
          "USB latency). Drift from the slope of the skew over an epoch, "
          "+ = clock slower than the source.\n")
        w("| node | requests | responses | faulty slots | stray | gaps | "
          "reports missing | w.max us | queue max | skew ms | drift ppm | status |")
        w("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
        for a in [addr(x) for x in T] + [SINK]:
            b = self.boards[a]
            k = self.nodes.get(a, collections.Counter())
            p = drift_ppm(b.drift)
            if p is None:
                p = b.ppm
            st = "failed" if b.failed else \
                ("no USB" if b.fd is None else "ok")
            w(f"| {a} | {k['requests']:,} | {k['responses']:,} | {k['error_slots']} | "
              f"{k['stray']} | {k['gaps']} | {k['missing']} | "
              f"{self.node_wait.get(a, '')} | {self.node_queue.get(a, '')} | "
              f"{'' if b.skew is None else f'{b.skew * 1000:+.1f}'} | "
              f"{'' if p is None else f'{p:+.1f}'} | {st} |")
        bq = self.boards[SOURCE]
        w(f"| {SOURCE} (source) | {self.requests:,} | | | | | | | | 0 | 0 | "
          f"{'no USB' if bq.fd is None else 'ok'} |")
        w("")

        w("## Epochs (last 15)\n")
        w("| epoch | start | duration | slots | faulty | end |")
        w("|---:|---|---|---:|---:|---|")
        eps = list(self.epochs[-15:])
        if self.ep:
            eps.append(dict(self.ep, duration=t - self.ep["t"], end="running"))
        for e in eps:
            w(f"| {e['no']} | {e['start']} | {duration(e['duration'])} | {e['slots']} | "
              f"{e['errors']} | {e['end']} |")
        w("")

        w("## Last resets\n")
        w("```")
        for z, ep, g in self.reset_list:
            w(f"{z}  epoch {ep}: {g}")
        w("```\n")

        w("## Last faulty slots\n")
        w("```")
        if not self.error_slots:
            w("none")
        for z in self.error_slots:
            w(z)
        w("```\n")

        w("## Last events\n")
        w("```")
        for z in self.events:
            w(z)
        w("```")

        tmp = self.dir / "report.md.tmp"
        tmp.write_text("\n".join(L) + "\n")
        os.replace(tmp, self.dir / "report.md")
        self.last_report = t

    # ---------------- Procedure ----------------

    def stop(self, reason):
        """End the test; the main loop then runs out.

        Args:
            reason: Text for log and report.
        """
        if self.running:
            self.running = False
            self.end_reason = reason
            self.event(f"END: {reason}")

    def run(self):
        """Main loop: read, analyze, watch, report -- until the end."""
        # Relative to the project, so that no user or folder name ends up
        # in the logs.
        try:
            where = self.dir.resolve().relative_to(ROOT)
        except ValueError:
            where = self.dir.name
        self.event(f"long-run test started, output {where}")
        self.check_devices()
        missing = [a for a, b in self.boards.items() if b.fd is None]
        if missing:
            self.event(f"not on USB at start: {' '.join(missing)}")
        if self.boards[SOURCE].fd is None:
            sys.exit("The source is not on USB -- no reset without it.")
        time.sleep(1)
        self.reset("start", "start")

        end = self.start + self.args.hours * 3600 if self.args.hours else None
        last_devices = 0

        while self.running:
            for key, _ in self.sel.select(timeout=0.2):
                self.read(key.data, time.monotonic())
            t = time.monotonic()
            if t - last_devices > 0.5:
                self.check_devices()
                last_devices = t
            if not self.awaiting_start:
                self.finish_slots(t)
            self.watchdog(t)
            if end and t > end:
                self.stop(f"planned duration of {self.args.hours} h reached")
            if t - self.last_report > 10 or (self.n_slots and
                                             t - self.last_report > SLOT_S):
                self.report()

        self.close_epoch(self.end_reason)
        self.report()
        for b in self.boards.values():
            b.close()
        print(f"\nReport: {self.dir / 'report.md'}")


def median_or_none(v):
    """Median of a list.

    Args:
        v: List of numbers, may be empty.

    Returns:
        The median, None for an empty list.
    """
    return statistics.median(v) if v else None


def percent(v):
    """Format a share as a percentage.

    Args:
        v: Share (0.25 = 25 %) or None.

    Returns:
        Text like '25.0 %', empty for None.
    """
    return "" if v is None else f"{100 * v:.1f} %"


def drift_ppm(points):
    """Drift of a clock from the slope of the skew.

    Args:
        points: List of (t_source, skew) in seconds.

    Returns:
        Drift in ppm (+ = slower than the source), or None with fewer
        than 20 points or less than 120 s of measurement.
    """
    if len(points) < 20 or points[-1][0] - points[0][0] < 120:
        return None
    xs = [p[0] for p in points]
    ys = [p[1] for p in points]
    mx, my = statistics.fmean(xs), statistics.fmean(ys)
    var = sum((x - mx) ** 2 for x in xs)
    if var == 0:
        return None
    return sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / var * 1e6


def main():
    """Parse the command line, flash if requested and start the test."""
    ap = argparse.ArgumentParser(description="Long-run test in workload mode")
    ap.add_argument("--hours", type=float, default=0,
                    help="planned duration, 0 = until Ctrl+C (default)")
    ap.add_argument("--error-reset", type=int, default=None,
                    help="reset after this many faulty slots in a row "
                         "(default 2, with --fault 3 * N)")
    ap.add_argument("--max-epoch", type=float, default=30,
                    help="minutes until the scheduled reset (default 30)")
    ap.add_argument("--max-skew-ms", type=float, default=75,
                    help="largest allowed span of the slot boundaries (default 75, "
                         "hard limit is the START window of 100)")
    ap.add_argument("--flash", action="store_true",
                    help="build the workload firmware first and flash all boards")
    ap.add_argument("--targets", default="0x7FFE",
                    help="targets of the requests as a bit mask over the address "
                         "(default 0x7FFE = all 14); checked against the firmware")
    ap.add_argument("--route", choices=["both", "e-cube", "balanced"],
                    default="both", help="routing (default both, alternating)")
    ap.add_argument("--no-rearm", action="store_true",
                    help="firmware rearms its state machines only after the lead "
                         "time, not every slot; checked against the firmware")
    ap.add_argument("--fault", default="", metavar="NODE:extra:N",
                    help="firmware in which NODE gives its output strobe an "
                         "extra pulse in every N-th slot (e.g. 0100:extra:4); "
                         "checked against the firmware")
    ap.add_argument("--net", choices=["pio", "spi", "spi-irq"], default="pio",
                    help="transport layer (CUBE_NET, default pio); "
                         "checked against the firmware")
    ap.add_argument("--cpuload", action="store_true",
                    help="firmware with the CPU load meter (CUBE_CPULOAD); "
                         "checked against the firmware")
    ap.add_argument("--cycles", nargs="?", const="calls", default=None,
                    choices=("calls", "passes"),
                    help="firmware with the cycle accounting on the transit "
                         "nodes (CUBE_CYCLES; 'passes': per pass of the main "
                         "loop, CUBE_CYCLES_PASS); writes cycles.csv; "
                         "checked against the firmware")
    ap.add_argument("--curve", action="store_true",
                    help="firmware with the fine level plan for load curves "
                         "(CUBE_WL_CURVE); checked against the firmware")
    ap.add_argument("--dir", default=str(
        ROOT / "measurements" / f"longrun-{datetime.now():%Y%m%d-%H%M%S}"))
    args = ap.parse_args()
    if args.fault:
        parts = args.fault.split(":")
        if (len(parts) != 3 or parts[0] not in [addr(x) for x in T]
                or parts[1] != "extra" or not parts[2].isdigit()
                or int(parts[2]) < 1):
            sys.exit("--fault: NODE:extra:N with a transit node, e.g. 0100:extra:4")
    if args.error_reset is None:
        args.error_reset = 3 * int(args.fault.split(":")[2]) if args.fault else 2

    if args.flash:
        if not firmware.deploy("workload", targets=args.targets,
                               route=args.route, rearm=not args.no_rearm,
                               fault=args.fault, net=args.net,
                               cpuload=args.cpuload, cycles=args.cycles,
                               curve=args.curve):
            sys.exit("Build or flash failed")
        time.sleep(3)

    lr = LongRun(args)
    signal.signal(signal.SIGINT, lambda *_: lr.stop("aborted (Ctrl+C)"))
    signal.signal(signal.SIGTERM, lambda *_: lr.stop("aborted (SIGTERM)"))
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    lr.run()


if __name__ == "__main__":
    main()
