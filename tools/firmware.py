#!/usr/bin/env python3
"""Build firmware and put it on the boards -- the only way to do so.
All other tools (bench, cube, bootsel, longrun.py) call it.

    firmware.py build   [--workload | --nodetest ADDR|all]
                        [--targets MASK] [--route R] [--rot N] [--no-rearm]
                        [--fault NODE:extra:N] [--net pio|spi|spi-irq] [--cpuload]
                        [--cycles [calls|passes]] [--curve]
    firmware.py flash   [--uf2 FILE] [--ser SER] [--force]
                        [all | ADDR ...]
    firmware.py deploy  [build options] [all | ADDR ...]

Build
-----
Sets ALL test mode options explicitly on every call. CMake remembers
options in its cache; whoever sets only some of them easily builds with
leftovers of the previous run.

Flash
-----
picotool NEVER writes to the flash. An aborted "picotool load" used to
leave half images behind, with which boards no longer got as far as
USB.

Before anything is flashed, tools/ports.map is checked against reality:
for every board running firmware, the USB port can be read from its
serial number. If a single entry does not match (e.g. after swapping
USB cables), nothing is flashed -- otherwise a BOOTSEL drive would be
attributed to the wrong board, and the wrong image would land on it.

Per board:

  1. Identify the board: by its flash serial number (tools/boards.map),
     while firmware is running. The USB product name has to match the
     address, otherwise the run aborts (--force overrides this).
  2. Send it into BOOTSEL mode: briefly set the board's USB console to
     1200 baud -- the Pico SDK then starts the boot ROM. This hits
     exactly this board, because it goes through its own port;
     picotool ("reboot -u -f") only if that does not work. If the board
     is already in BOOTSEL mode, this step is skipped -- but only if it
     is not at the same time on USB with firmware: then the BOOTSEL
     device on its port is a different board.
  3. Assign the BOOTSEL drive: by its USB port (tools/ports.map),
     because the serial number of the boot ROM is not unique. Without
     ports.map there may only be one BOOTSEL device.
  4. Wait for the drive and mount it. The block device only appears
     about 1 s after the mode change, and udisks accepts it a little
     later still -- an immediate attempt fails.
  5. Copy the UF2. The boot ROM only starts once all blocks are there;
     an aborted copy leaves the board in BOOTSEL mode.
  6. Wait until the board is back with its serial number and the right
     product name -- or, after flash_nuke, in BOOTSEL mode again.

The source always comes LAST. After starting, it resets the cube over
the RUN line as soon as it has a console, or after waiting 8 s for one.
A node that is in BOOTSEL mode at that moment starts its old firmware
-- this used to hit 0010 regularly, which came three boards after the
source. After the source, flash() therefore briefly opens its console so
that the reset comes right away, and waits until all nodes are back.
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import termios
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import ROOT, BUILD, TOOLS, SOURCE, SINK, ALL, serials, ports  # noqa: E402

NUKE = TOOLS / "flash_nuke.uf2"

# Installation of the Pico extension for VS Code. Every external program
# is looked for there first, then in PATH; PICO_SDK_PATH and PICOTOOL
# in the environment override both.
PICO_HOME = Path.home() / ".pico-sdk"


# ------------------------------------------------------------
# External programs
# ------------------------------------------------------------

def cmake_version(name):
    """Version the project pins in CMakeLists.txt (Pico extension block).

    Args:
        name: Variable, e.g. 'sdkVersion' or 'picotoolVersion'.

    Returns:
        The value, or None if the variable is not set there.
    """
    m = re.search(rf"^set\({name} (\S+)\)", (ROOT / "CMakeLists.txt").read_text(),
                  re.M)
    return m.group(1) if m else None


def _newest(pattern):
    """Newest match of a glob under PICO_HOME, by version number.

    Args:
        pattern: Glob relative to PICO_HOME, e.g. 'cmake/*/bin/cmake'.

    Returns:
        Path, or None if nothing matches.
    """
    def key(path):
        """Version numbers of the directory below PICO_HOME/<tool>/.

        Args:
            path: Match of the glob.

        Returns:
            List of the numbers in the version directory, for sorting.
        """
        return [int(n) for n in re.findall(r"\d+", path.relative_to(PICO_HOME).parts[1])]
    hits = sorted(PICO_HOME.glob(pattern), key=key)
    return hits[-1] if hits else None


def picotool():
    """Path of picotool: PICOTOOL, the extension's version, or PATH.

    Returns:
        Path as a string, or None if picotool is not installed.
    """
    if os.environ.get("PICOTOOL"):
        return os.environ["PICOTOOL"]
    pinned = PICO_HOME / f"picotool/{cmake_version('picotoolVersion')}/picotool/picotool"
    if pinned.is_file():
        return str(pinned)
    return shutil.which("picotool")


# ------------------------------------------------------------
# Build
# ------------------------------------------------------------

def build_env():
    """Environment for CMake and Ninja.

    CMake and Ninja of the Pico extension come first in PATH (newest
    version); the SDK is the version CMakeLists.txt pins, unless
    PICO_SDK_PATH is set.

    Returns:
        Copy of os.environ with extended PATH and PICO_SDK_PATH.
    """
    env = dict(os.environ)
    dirs = [p.parent for p in (_newest("cmake/*/bin/cmake"),
                               _newest("ninja/*/ninja")) if p]
    env["PATH"] = os.pathsep.join([str(d) for d in dirs] + [env.get("PATH", "")])
    sdk = PICO_HOME / f"sdk/{cmake_version('sdkVersion')}"
    if sdk.is_dir():
        env.setdefault("PICO_SDK_PATH", str(sdk))
    return env


def build_problems(env):
    """What is missing for building, as readable lines.

    Args:
        env: Environment from build_env().

    Returns:
        List of problems; empty if building can start.
    """
    path = env.get("PATH")
    problems = []
    if not shutil.which("cmake", path=path):
        problems.append("cmake not found (Pico extension for VS Code, or install cmake)")
    sdk = env.get("PICO_SDK_PATH")
    if not sdk or not (Path(sdk) / "external/pico_sdk_import.cmake").is_file():
        problems.append(f"Pico SDK {cmake_version('sdkVersion')} not found: "
                        "install it with the Pico extension or set PICO_SDK_PATH")
    return problems


def build(mode="bench", dut="all", targets="0x7FFE", route="both", rot=0,
          rearm=True, fault="", net="pio", cpuload=False, cycles=False,
          curve=False, log=print):
    """Build the firmware, all test mode options set explicitly.

    Args:
        mode: 'bench', 'workload' or 'nodetest'.
        dut: Node test: address of the DUT or 'all'.
        targets: Workload: targets as a bit mask, e.g. '0x7FFE'.
        route: Workload: 'both', 'e-cube' or 'balanced'.
        rot: Workload: rotate the dimensions, 0..3.
        rearm: Rearm the state machines at every slot boundary; False
            only at the end of the lead time (all modes).
        fault: Workload: fault injection 'node:extra:every', e.g.
            '0100:extra:4'; empty = off (transit/fault.h).
        net: Transport layer (common/net.h): 'pio', 'spi' or 'spi-irq'.
        cpuload: Workload: measure the CPU load of core 0
            (common/cpuload.h).
        cycles: Workload: cycle accounting of core 0 on the transit
            nodes (common/cycles.h): False/None = off, 'calls' (or
            True) = time the transport calls, 'passes' = time whole
            passes of the main loop (CUBE_CYCLES_PASS).
        curve: Workload: fine level plan for load curves
            (CUBE_WL_CURVE, common/workload.h).
        log: Output function for progress and errors.

    Returns:
        True if configuring and building succeeded.
    """
    options = [
        f"-DCUBE_NODETEST={dut if mode == 'nodetest' else ''}",
        f"-DCUBE_WORKLOAD={'ON' if mode == 'workload' else 'OFF'}",
        f"-DCUBE_WL_TARGETS={targets}",
        f"-DCUBE_WL_ROT={rot}",
        f"-DCUBE_WL_ECUBE_ONLY={'ON' if route == 'e-cube' else 'OFF'}",
        f"-DCUBE_WL_BALANCED_ONLY={'ON' if route == 'balanced' else 'OFF'}",
        f"-DCUBE_REARM={'ON' if rearm else 'OFF'}",
        f"-DCUBE_FAULT={fault}",
        f"-DCUBE_NET={net}",
        f"-DCUBE_CPULOAD={'ON' if cpuload else 'OFF'}",
        f"-DCUBE_CYCLES={'ON' if cycles else 'OFF'}",
        f"-DCUBE_CYCLES_PASS={'ON' if cycles == 'passes' else 'OFF'}",
        f"-DCUBE_WL_CURVE={'ON' if curve else 'OFF'}",
    ]
    description = {"bench": "single-path benchmark",
                   "workload": f"workload (targets {targets}, routing {route}, "
                               f"rotation {rot})",
                   "nodetest": f"node test {dut}"}[mode]
    if not rearm:
        description += ", without rearm"
    if fault:
        description += f", fault {fault}"
    if net != "pio":
        description += f", transport {net}"
    if cpuload:
        description += ", CPU load meter"
    if cycles:
        description += (", cycle accounting per pass" if cycles == "passes"
                        else ", cycle accounting")
    if curve:
        description += ", level plan for load curves"
    log(f"Building {description} ...")
    env = build_env()
    problems = build_problems(env)
    if problems:
        log("Cannot build:")
        for p in problems:
            log(f"    {p}")
        return False
    # Ninja only when the build directory is new: CMake refuses to
    # change the generator of an existing cache.
    if (not (BUILD / "CMakeCache.txt").exists()
            and shutil.which("ninja", path=env["PATH"])):
        options = ["-G", "Ninja"] + options
    for cmd in (["cmake", "-S", str(ROOT), "-B", str(BUILD)] + options,
                ["cmake", "--build", str(BUILD), "-j8"]):
        r = subprocess.run(cmd, env=env, capture_output=True, text=True)
        if r.returncode != 0:
            log("Build failed:")
            log("\n".join((r.stdout + r.stderr).splitlines()[-25:]))
            return False
    return True


def uf2_for(address):
    """Path of the image for an address in the current build.

    Args:
        address: Address like '0110'.

    Returns:
        Path of the UF2 file in build/.
    """
    if address == SOURCE:
        return BUILD / "source" / "cube_source.uf2"
    if address == SINK:
        return BUILD / "sink" / "cube_sink.uf2"
    return BUILD / "transit" / f"cube_transit_{address}.uf2"


# ------------------------------------------------------------
# USB state of a board
# ------------------------------------------------------------

def product_name(address):
    """Part of the USB name the firmware of an address reports.

    Args:
        address: Address like '0110'.

    Returns:
        e.g. 'Cube_Transit_0110'; this is how it appears in the link
        under /dev/serial/by-id/.
    """
    if address == SOURCE:
        return "Cube_Source_0000"
    if address == SINK:
        return "Cube_Sink_1111"
    return f"Cube_Transit_{address}"


def tty(ser):
    """Device link of a board with running firmware.

    Args:
        ser: Flash serial number.

    Returns:
        Path under /dev/serial/by-id/, or None if the board is not on
        USB with firmware right now.
    """
    hits = glob.glob(f"/dev/serial/by-id/*_{ser}-if00")
    return hits[0] if hits else None


def usb_port(ser):
    """USB port at which a board with running firmware is attached.

    Args:
        ser: Flash serial number.

    Returns:
        Port as a sysfs path like '7-1.3', or None if the board is not on
        USB with firmware right now.
    """
    device = tty(ser)
    if not device:
        return None
    # /sys/class/tty/ttyACMn/device is the USB interface, e.g. .../7-1.3:1.0
    interface = Path("/sys/class/tty") / Path(os.path.realpath(device)).name / "device"
    try:
        return interface.resolve().parent.name
    except OSError:
        return None


def check_ports():
    """Compare tools/ports.map with the ports the boards are actually on.

    Only boards running firmware can be checked; boards in BOOTSEL mode
    or not on USB are skipped.

    Returns:
        List of mismatches as text; empty if ports.map is right or
        missing.
    """
    mapped = ports()
    wrong = []
    for address, ser in serials().items():
        real = usb_port(ser)
        if real and address in mapped and mapped[address] != real:
            wrong.append(f"{address}: ports.map says {mapped[address]}, "
                         f"the board is on {real}")
    return wrong


def _sysfs(port, file):
    """Read a file of a USB device in sysfs.

    Args:
        port: USB port as a sysfs path, e.g. '1-2.3'.
        file: Name of the file, e.g. 'idProduct'.

    Returns:
        Content without whitespace, or None if it does not exist.
    """
    try:
        return (Path("/sys/bus/usb/devices") / port / file).read_text().strip()
    except OSError:
        return None


def is_bootsel(port):
    """Is a board in BOOTSEL mode attached to a port?

    Args:
        port: USB port as a sysfs path.

    Returns:
        True for vendor 2e8a, product 0003 (RP2040 boot ROM).
    """
    return (_sysfs(port, "idVendor") == "2e8a" and
            _sysfs(port, "idProduct") == "0003")


def bootsel_ports():
    """All USB ports that currently have a board in BOOTSEL mode.

    Returns:
        Sorted list of the ports.
    """
    return sorted(p.name for p in Path("/sys/bus/usb/devices").iterdir()
                  if ":" not in p.name and is_bootsel(p.name))


def partition(port):
    """Partition of the BOOTSEL drive on a port, once it is there.

    Args:
        port: USB port as a sysfs path.

    Returns:
        Device file like '/dev/sda1', or None as long as it is missing.
    """
    blocks = glob.glob(f"/sys/bus/usb/devices/{port}/{port}:1.0/"
                       f"host*/target*/*/block/*")
    if not blocks:
        return None
    dev = f"/dev/{Path(blocks[0]).name}1"
    return dev if os.path.exists(dev) else None


def via_1200_baud(device):
    """Send a board into BOOTSEL mode through its USB console.

    Briefly sets the console to 1200 baud; the Pico SDK then starts the
    boot ROM. Errors on closing are expected -- the board is already
    restarting.

    Args:
        device: Device link of the console (tty()).
    """
    try:
        fd = os.open(device, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            attr = termios.tcgetattr(fd)
            attr[4] = attr[5] = termios.B1200
            termios.tcsetattr(fd, termios.TCSANOW, attr)
        finally:
            os.close(fd)
    except OSError:
        pass        # the board is already restarting -- intended


def via_picotool(ser):
    """Send a board into BOOTSEL mode with picotool (fallback).

    Args:
        ser: Flash serial number.
    """
    tool = picotool()
    if not tool:
        raise FlashError("not reachable over its console, and picotool "
                         "(fallback) is not installed")
    subprocess.run([tool, "reboot", "-u", "-f", "--ser", ser],
                   capture_output=True, text=True, timeout=20)


def mount_point(dev):
    """Where is a drive mounted?

    Args:
        dev: Device file like '/dev/sda1'.

    Returns:
        Mount point or None.
    """
    r = subprocess.run(["findmnt", "-rn", "-o", "TARGET", "-S", dev],
                       capture_output=True, text=True)
    return r.stdout.strip().splitlines()[0] if r.stdout.strip() else None


def wait_for(condition, timeout, step=0.2):
    """Check a condition repeatedly until it holds or the timeout ends.

    Args:
        condition: Function without arguments.
        timeout: At most this many seconds.
        step: Pause between two checks in seconds.

    Returns:
        The first true result of condition(), otherwise its last one.
    """
    end = time.monotonic() + timeout
    while True:
        value = condition()
        if value or time.monotonic() > end:
            return value
        time.sleep(step)


def mount(dev, timeout=20, abort=lambda: False):
    """Mount a drive.

    The desktop often mounts RPI-RP2 drives by itself -- then its mount
    point is used.

    Args:
        dev: Device file like '/dev/sda1'.
        timeout: Try for at most this many seconds.
        abort: Function without arguments; if it returns True, waiting
            ends early (the board has left BOOTSEL mode).

    Returns:
        Mount point, or None on abort or failure.
    """
    ABORT = object()

    def attempt():
        """One mount attempt.

        Returns:
            Mount point, ABORT or None.
        """
        if abort():
            return ABORT
        m = mount_point(dev)
        if m:
            return m
        subprocess.run(["udisksctl", "mount", "-b", dev],
                       capture_output=True, text=True)
        return mount_point(dev)

    m = wait_for(attempt, timeout, step=0.5)
    return None if m is ABORT else m


# ------------------------------------------------------------
# Flashing one board
# ------------------------------------------------------------

class FlashError(Exception):
    """A board could not be flashed; the text says why."""
    pass


class BackInFirmware(FlashError):
    """The board left BOOTSEL mode before it was flashed."""
    pass


def flash_board(address, uf2, ser=None, force=False, log=print):
    """Flash one board.

    If it leaves BOOTSEL mode before the drive is mounted -- for example
    because the source is resetting the cube right then --, the process
    starts over (up to three times).

    Args:
        address: Address like '0110'.
        uf2: Path of the image.
        ser: Serial number instead of the one from boards.map.
        force: Do not check the product name before and after flashing.
        log: Output function.

    Raises:
        FlashError: The board could not be flashed.
    """
    for attempt in range(1, 4):
        try:
            _flash_board(address, uf2, ser, force, log)
            return
        except BackInFirmware as e:
            log(f"    attempt {attempt}: {e} -- once more")
    raise FlashError("keeps leaving BOOTSEL mode by itself")


def _flash_board(address, uf2, ser, force, log):
    """One attempt of flash_board(), steps 1 to 6 (see module header).

    Args:
        address: Address like '0110'.
        uf2: Path of the image.
        ser: Serial number or None (then from boards.map).
        force: Do not check the product name.
        log: Output function.

    Raises:
        BackInFirmware: The board left BOOTSEL mode early.
        FlashError: Any other failure.
    """
    ser = ser or serials().get(address)
    port = ports().get(address)
    bootsel_after_flash = Path(uf2).resolve() == NUKE.resolve()

    if not Path(uf2).exists():
        raise FlashError(f"no image: {uf2}")

    def back():
        """Is the board back on USB with firmware instead of in BOOTSEL mode?

        Returns:
            True if its console is there and the port reports no BOOTSEL.
        """
        return ser and tty(ser) and not (port and is_bootsel(port))

    # 1./2. Get it into BOOTSEL mode
    if port and is_bootsel(port):
        if ser and tty(ser):
            raise FlashError(f"port {port} shows a BOOTSEL drive, but this "
                             f"board is on USB with firmware -- the drive "
                             f"belongs to another board (tools/ports.map wrong?)")
        log("    already in BOOTSEL mode")
    else:
        if not ser:
            raise FlashError("no serial number in tools/boards.map")
        device = tty(ser)
        if not device:
            raise FlashError("neither on USB with firmware nor in BOOTSEL mode")
        if not force and product_name(address) not in device:
            raise FlashError(f"reports as {Path(device).name} -- wrong "
                             f"board? (--force if intended)")
        if not port:
            others = bootsel_ports()
            if others:
                raise FlashError(f"without ports.map no other board may be in "
                                 f"BOOTSEL mode (ports {', '.join(others)})")
        for attempt, way in enumerate(("1200 baud", "1200 baud", "picotool"), 1):
            if way == "picotool":
                via_picotool(ser)
            elif tty(ser):
                via_1200_baud(tty(ser))
            if port:
                ok = wait_for(lambda: is_bootsel(port), 5)
            else:
                ok = wait_for(lambda: len(bootsel_ports()) == 1, 5)
            if ok:
                break
            log(f"    attempt {attempt} ({way}): not in BOOTSEL mode")
        else:
            others = [p for p in bootsel_ports() if p != port]
            raise FlashError("does not go into BOOTSEL mode" +
                             (f"; BOOTSEL drive on port {', '.join(others)} "
                              f"instead (tools/ports.map wrong?)" if others else ""))
        if not port:
            port = bootsel_ports()[0]

    # 3./4. Mount the drive
    dev = wait_for(lambda: partition(port) or back(), 10)
    if not dev or back():
        if back():
            raise BackInFirmware("left BOOTSEL mode by itself")
        raise FlashError(f"no BOOTSEL drive on port {port}")
    mnt = mount(dev, abort=back)
    if not mnt:
        if back():
            raise BackInFirmware("left BOOTSEL mode by itself")
        raise FlashError(f"drive {dev} cannot be mounted")

    # 5. Copy
    try:
        shutil.copyfile(uf2, Path(mnt) / Path(uf2).name)
        os.sync()
    except OSError as e:
        # If the board restarts during sync already, the drive vanishes
        # -- that is not an error, as long as it comes back.
        log(f"    note while copying: {e}")

    # 6. Check the return
    if bootsel_after_flash:
        time.sleep(1)
        if not wait_for(lambda: is_bootsel(port) and partition(port), 20):
            raise FlashError("not back in BOOTSEL mode after flash_nuke")
        return
    if not ser:
        log("    no serial number known -- return cannot be checked")
        return
    device = wait_for(lambda: tty(ser), 30, step=0.5)
    if not device:
        raise FlashError("did not come back after flashing")
    if not force and product_name(address) not in device:
        raise FlashError(f"came back as {Path(device).name} -- wrong image?")


def restarted_since(ser, t0):
    """Whether a board came onto USB anew after a point in time.

    A board that restarts drops off USB and enumerates again; udev then
    creates its link under /dev/serial/by-id/ anew. A board that kept
    running keeps its old link.

    Args:
        ser: Flash serial number.
        t0: Point in time (time.time()).

    Returns:
        True if its device link is younger than t0.
    """
    link = tty(ser)
    try:
        return bool(link) and os.lstat(link).st_mtime >= t0
    except OSError:
        return False


def await_cube_reset(log=print):
    """Trigger the start reset of the freshly flashed source right away.

    Briefly opens the console of the source -- then it does not wait
    8 s for one but resets the cube immediately -- and waits until all
    nodes are back on USB afterwards. Every node has to have restarted,
    i.e. enumerated anew: one that is merely still on USB did not see
    the pulse on the RUN line (section 2 of DOCUMENTATION.md), and its
    clock would not match the source's.

    Args:
        log: Output function.

    Raises:
        FlashError: Nodes missing or not restarted after the reset.
    """
    sers = serials()
    source = tty(sers.get(SOURCE, "-"))
    if not source:
        return
    t0 = time.time()
    try:
        fd = os.open(source, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        time.sleep(2.0)             # console open -> reset after ~0.6 s
        os.close(fd)
    except OSError:
        pass
    nodes = {a: s for a, s in sers.items() if a != SOURCE}
    time.sleep(1.0)
    if not wait_for(lambda: all(restarted_since(s, t0)
                                for s in nodes.values()), 20, step=0.5):
        missing = [a for a, s in nodes.items() if not tty(s)]
        stale = [a for a, s in nodes.items()
                 if tty(s) and not restarted_since(s, t0)]
        raise FlashError(
            "cube reset incomplete --"
            + (f" not on USB: {' '.join(missing)}" if missing else "")
            + (f" did not restart (RUN line?): {' '.join(stale)}"
               if stale else ""))
    log("Cube reset after the start of the source, all nodes restarted")


def flash(addresses, uf2=None, ser=None, force=False, log=print):
    """Flash boards one after the other, the source last.

    Args:
        addresses: List of addresses.
        uf2: One image for all; None takes each board's image from the build.
        ser: Serial number instead of boards.map (only useful for one board).
        force: Do not check the product name.
        log: Output function.

    Returns:
        List of the addresses that failed; empty on success.
    """
    # The source last: its cube reset at startup must not hit a node in
    # the middle of flashing.
    addresses = sorted(addresses, key=lambda a: a == SOURCE)
    if not shutil.which("udisksctl"):
        log("udisksctl not found (package udisks2) -- nothing flashed")
        return list(addresses)
    wrong = check_ports()
    if wrong:
        log("tools/ports.map does not match the USB ports -- nothing flashed:")
        for w in wrong:
            log(f"    {w}")
        return list(addresses)
    failed = []
    for a in addresses:
        file = uf2 or uf2_for(a)
        log(f"{a}: {Path(file).name}")
        try:
            flash_board(a, file, ser=ser, force=force, log=log)
            log("    ok")
            if a == SOURCE and not uf2:
                await_cube_reset(log)
        except (FlashError, subprocess.TimeoutExpired) as e:
            log(f"    FAILED: {e}")
            failed.append(a)
    if len(addresses) > 1:
        log(f"{len(addresses) - len(failed)} of {len(addresses)} boards flashed"
            + (f", failed: {' '.join(failed)}" if failed else ""))
    return failed


def deploy(mode="bench", addresses=None, log=print, **build_options):
    """Build and put it on the boards.

    Args:
        mode: 'bench', 'workload' or 'nodetest'.
        addresses: List of addresses; None means all 16.
        log: Output function.
        **build_options: Further arguments for build() (dut, targets,
            route, rot, rearm, fault, net, cpuload, cycles, curve).

    Returns:
        True if building and flashing all boards succeeded.
    """
    if not build(mode, log=log, **build_options):
        return False
    return not flash(addresses or ALL, log=log)


# ------------------------------------------------------------
# Command line
# ------------------------------------------------------------

def _build_options(ap):
    """Attach the common build options to a parser.

    Args:
        ap: argparse parser or subparser.
    """
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--workload", action="store_true", help="workload")
    g.add_argument("--nodetest", metavar="ADDR",
                   help="node test for an address (e.g. 1110) or 'all'")
    ap.add_argument("--targets", default="0x7FFE",
                    help="workload: targets as a bit mask (default 0x7FFE)")
    ap.add_argument("--route", choices=["both", "e-cube", "balanced"],
                    default="both", help="workload: routing (default both)")
    ap.add_argument("--rot", type=int, default=0,
                    help="workload: rotate the dimensions, 0..3 (default 0)")
    ap.add_argument("--no-rearm", action="store_true",
                    help="rearm the state machines only after the lead time, "
                         "not at every slot boundary (all modes)")
    ap.add_argument("--fault", default="", metavar="NODE:extra:N",
                    help="workload: NODE gives its output strobe an extra "
                         "pulse in every N-th slot, e.g. 0100:extra:4")
    ap.add_argument("--net", choices=["pio", "spi", "spi-irq"], default="pio",
                    help="transport layer (common/net.h, default pio)")
    ap.add_argument("--cpuload", action="store_true",
                    help="workload: measure the CPU load of core 0 "
                         "(common/cpuload.h)")
    ap.add_argument("--cycles", nargs="?", const="calls", default=None,
                    choices=("calls", "passes"),
                    help="workload: cycle accounting of core 0 on the "
                         "transit nodes (common/cycles.h); 'calls' (default) "
                         "times the transport calls, 'passes' whole passes "
                         "of the main loop")
    ap.add_argument("--curve", action="store_true",
                    help="workload: fine level plan for load curves, 1000/s "
                         "steps to 150k, 10000/s to 580k, max "
                         "(common/workload.h)")


def _addresses(values):
    """Check addresses from the command line.

    Args:
        values: List from the command line; empty or ['all'] means all.

    Returns:
        List of valid addresses.
    """
    if not values or values == ["all"]:
        return list(ALL)
    for a in values:
        if a not in ALL:
            sys.exit(f"unknown address: {a}")
    return values


def main():
    """Parse the command line and run the command.

    Returns:
        0 on success, otherwise 1.
    """
    ap = argparse.ArgumentParser(description="Build and flash firmware")
    sub = ap.add_subparsers(dest="command", required=True)

    b = sub.add_parser("build", help="build the firmware")
    _build_options(b)

    f = sub.add_parser("flash", help="flash boards")
    f.add_argument("--uf2", help="one image for all named boards "
                                 "(e.g. tools/flash_nuke.uf2)")
    f.add_argument("--ser", help="serial number instead of boards.map (one board only)")
    f.add_argument("--force", action="store_true",
                   help="do not check the product name")
    f.add_argument("addresses", nargs="*", help="addresses or 'all' (default)")

    d = sub.add_parser("deploy", help="build and flash all boards")
    _build_options(d)
    d.add_argument("addresses", nargs="*", help="addresses or 'all' (default)")

    args = ap.parse_args()

    if args.command in ("build", "deploy"):
        mode = ("nodetest" if args.nodetest else
                "workload" if args.workload else "bench")
        opts = dict(dut=args.nodetest or "all", targets=args.targets,
                    route=args.route, rot=args.rot, rearm=not args.no_rearm, fault=args.fault,
                    net=args.net, cpuload=args.cpuload, cycles=args.cycles,
                    curve=args.curve)
        if args.command == "build":
            return 0 if build(mode, **opts) else 1
        ok = deploy(mode, _addresses(args.addresses), **opts)
        return 0 if ok else 1

    addresses = _addresses(args.addresses)
    if args.ser and len(addresses) != 1:
        sys.exit("--ser only together with exactly one address")
    return 1 if flash(addresses, uf2=args.uf2, ser=args.ser,
                      force=args.force) else 0


if __name__ == "__main__":
    sys.exit(main())
