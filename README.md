# PIO cube

A directed 4D hypercube of sixteen Raspberry Pi Pico (RP2040). All of
the packet routing runs in the PIO blocks: every transit node receives,
arbitrates and forwards without its CPU touching a single bit. The CPU
only creates and consumes packets.

```
0000 (source) --> 14 transit nodes --> 1111 (sink)
32 directed edges, 4 wires per edge, source routing with 2-bit tokens
```

For comparison the same cube also runs with an SPI transport, selected
at build time with `CUBE_NET` (default `pio`). With `spi` the links
carry SPI frames, still driven by PIO state machines, but the transit
nodes no longer route in PIO: the CPU receives every packet and passes
it on itself, polling its receive FIFOs (`spi`) or driven by interrupts
(`spi-irq`). Wiring, packet format, test modes and analysis stay the
same, so the variants can be compared directly (DOCUMENTATION.md,
section 4).

Measurements use three test modes that synchronise all boards through
a common clock (RUN line, slots of 2 s, no control channel):

| Mode | What it measures |
|---|---|
| single-path benchmark | each of the 152 directed paths on its own |
| workload | request -> response: the source as client, every node responds to the sink after a random processing time |
| node test | a single node with all inputs under full load |

State of the measurements: workload up to 138 800 transactions/s
(balanced routing), a long run over 15 h with 3.5 billion transactions
and a packet error rate of 2e-9. Details in
<a href="DOCUMENTATION.md">DOCUMENTATION.md</a>.

## Requirements

- 16 Raspberry Pi Pico, wired as in DOCUMENTATION.md, section 2
- Pico SDK 2.3.0 with the ARM toolchain, CMake and Ninja, most easily
  via the Pico extension for VS Code (`~/.pico-sdk`), which the tools
  find by themselves. Without it: set `PICO_SDK_PATH` and put `cmake`,
  `ninja` and `arm-none-eabi-gcc` in `PATH`. picotool is optional (only
  a fallback); `PICOTOOL` points to it if it is not found.
- Linux with `udisksctl`; Python 3 (standard library only, except
  `tools/analyze_curve.py --plot`, which needs matplotlib)
- `tools/flash_nuke.uf2` only for resetting to factory state, from
  [pico-examples](https://github.com/raspberrypi/pico-examples/tree/master/flash/nuke)

The mapping address -> board is kept in `tools/boards.map` (flash
serial number) and `tools/ports.map` (USB port). Both depend on the
physical setup and are not versioned; templates sit next to them as
`*.example` (setup: DOCUMENTATION.md, section 8.5).

## Quick start

```bash
# Single-path benchmark: build, flash all 16, measure one pass
python3 tools/firmware.py deploy
tools/bench run 1

# Workload overnight (builds and flashes by itself)
systemd-inhibit --what=sleep:idle:handle-lid-switch python3 tools/longrun.py --flash

# Node test for node 1110 (builds and flashes by itself)
tools/bench node 1110 3
```

All measurements end up under `measurements/`.

## Repository layout

| Path | Content |
|---|---|
| `common/` | packet format, link protocol (PIO), schedule and test modes |
| `source/`, `transit/`, `sink/` | the three firmwares |
| `tools/` | building and flashing (`firmware.py`), recording, analysis, long-run test |
| `DOCUMENTATION.md` | setup, protocol, assumptions, limitations, results, planning |
| `CMakeLists.txt`, `Doxyfile` | build and CMake options, firmware API docs (`doxygen`) |

## Conventions

The Python tools have Google-style docstrings, the firmware has Doxygen
comments (details in DOCUMENTATION.md, section 1).
`python3 tools/check_docs.py` checks this; run it before every commit.

## License

BSD-3-Clause, see [LICENSE](LICENSE).
