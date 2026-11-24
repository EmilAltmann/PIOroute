# PIO cube: setup, protocol, tools

As of: 2026-10-15. This document records what the setup looks like,
how the nodes talk to each other, which assumptions were made and
where the limits are. It is meant to be extended -- please put new
findings into the matching section, open questions into
[section 11](#11-open-points).

Introduction and quick start: [README.md](README.md).

---

## Contents

1. [Overview](#1-overview)
2. [Hardware setup](#2-hardware-setup)
3. [Link protocol](#3-link-protocol)
4. [Node structure in PIO](#4-node-structure-in-pio)
5. [Packets and routing](#5-packets-and-routing)
6. [Common time base and slots](#6-common-time-base-and-slots)
7. [Tests](#7-tests)
8. [Tools](#8-tools)
9. [Assumptions and limitations](#9-assumptions-and-limitations)
10. [Results and findings](#10-results-and-findings)
11. [Open points](#11-open-points)
12. [Planning: next benchmarks](#12-planning-next-benchmarks)

---

## 1. Overview

Sixteen Raspberry Pi Pico (RP2040) form a **directed 4D hypercube**.
Every node has a 4-bit address; an edge always leads from one address
to one in which **exactly one more bit is set**. The graph is thus
acyclic:

| Role    | Address      | Inputs | Outputs | Firmware            |
|---------|--------------|-------:|--------:|---------------------|
| source  | `0000`       |      0 |       4 | `source/`           |
| transit | 14 nodes     |    1-3 |     3-1 | `transit/` (1 code) |
| sink    | `1111`       |      4 |       0 | `sink/`             |

32 directed edges in total, 24 different routes from the source to the
sink. A node with k set bits has k inputs and 4-k outputs.

All of the data transfer runs in the **PIO blocks**; the CPU only
creates and consumes packets. There is **no control channel** between
the boards apart from a shared RUN line.

### Directory structure

```
common/        shared headers and PIO programs
  packet.h       packet geometry, tokens, pin assignment, helpers
  link_config.h  PIO clock divider (LINK_CLKDIV)
  link_tx.pio    link sender (source)
  link_rx.pio    link receiver (sink)
  net.h          transport layer: contract of every implementation
  slot.h         common schedule: clock, slots, send window
  report.h       handing slot reports to core 1, console
  bench.h        single-path benchmark: paths
  workload.h     workload: load levels, route tables, payload
  cpuload.h      workload: CPU load meter of core 0 (CUBE_CPULOAD)
  cycles.h       workload: cycle accounting of core 0, transit (CUBE_CYCLES)
  nodetest.h     node test: configurations, feed/egress routes
source/        firmware of the source 0000
  main.c           startup
  source_hw.c/.h   board: RUN line, console
  source_net.h     transport of the source (four outputs)
  source_net_pio.c/.h  PIO implementation: four send SMs
  mode_*.c         one file per test mode
transit/       firmware of the transit nodes (one code, address by define)
  main.c           startup
  node_hw.c/.h     board: address, topology, output wiring
  node_net.h       transport of a transit node
  node_net_pio.c/.h  PIO implementation: router, input stages, injector
  mode_*.c         one file per test mode
  fault.h          fault injection: extra strobe pulse (CUBE_FAULT)
  input_stage.pio  input stage (PIO0)
  injector.pio     injector / token passer (PIO0)
  cube_router.pio  router (PIO1)
sink/          firmware of the sink 1111
  main.c, sink_hw.h, sink_net.h, sink_net_pio.c/.h, mode_*.c   as above
tools/         flashing, recording, analysis
measurements/  raw logs and analyses per run (local)
README.md      introduction and quick start
DOCUMENTATION.md  this document
```

### Conventions in the code

**Language.** Comments, docstrings, identifiers and output are in
English. The output formats of the firmware (`BENCH ...`,
`WLNODE ...`) are interfaces to the tools and are not changed in
passing. Logs of the earlier German firmware remain readable:
`tools/cubelog.py` translates their field names and values
(`OLD_KEYS`, `OLD_VALUES`), the German state is kept as the git tag
`german-final`.

**Python (`tools/*.py`): docstrings according to PEP 257 in Google
style.** Every module, every class and every function has a docstring.
The first line is a short sentence; then, if needed, an explanation and
the sections `Args:`, `Returns:`, `Yields:`, `Raises:`:

```python
def flash(addresses, uf2=None, log=print):
    """Flash boards one after the other, the source last.

    Args:
        addresses: List of addresses.
        uf2: One image for all; None takes each board's image from the build.
        log: Output function.

    Returns:
        List of the addresses that failed; empty on success.
    """
```

**C (firmware): Doxygen comments.** Every file starts with a block with
`@file` and `@brief`. Every function, every function-like macro and
every `typedef` has a comment `/** ... */` with `@brief`, and if needed
`@param` and `@return`. Struct fields are described with `/**< ... */`.
Public functions are documented at the prototype in the header,
`static` functions at their definition. Longer justifications ("why
like this and not otherwise") still belong in normal comments at the
place in the code they are about.

```c
/**
 * @brief Does a link have room for a packet?
 *
 * @param dim Dimension of the link = SM number.
 * @return true if at most two of the four slots are occupied.
 */
static inline bool net_link_free(uint dim);
```

**Checking:** `python3 tools/check_docs.py` reports every place where
something is missing and then ends with exit code 1. Run it before
every commit.

---

## 2. Hardware setup

### Wiring of a link

Every directed edge occupies **four lines** plus common ground.
Canonical pin block per dimension d (`packet.h`):

| Offset | Signal   | Direction              | GPIO for d=0..3   |
|-------:|----------|------------------------|-------------------|
|     +0 | `DATA`   | sender -> receiver     | 2, 6, 10, 14      |
|     +1 | `STROBE` | sender -> receiver     | 3, 7, 11, 15      |
|     +2 | `SELECT` | sender -> receiver     | 4, 8, 12, 16      |
|     +3 | `READY`  | receiver -> sender     | 5, 9, 13, 17      |

**Receiving side** (transit input, sink): always the canonical block of
the dimension.

**Sending side of the source**: also the canonical block, so source
and neighbour are connected GPIO to same GPIO (e.g. source link D3:
GP14-17 <-> GP14-17 at node `1000`).

**Sending side of a transit node**: the outputs share DATA and STROBE,
only SELECT is per output, READY stays on the canonical pin:

```
A.GP28 (OUT_DATA)      -> B.LINK_DATA(d)
A.GP27 (OUT_STROBE)    -> B.LINK_STROBE(d)
A.GP18+i (SELECT_i)    -> B.LINK_SELECT(d)   i = index of d among A's outputs
B.LINK_READY(d)        -> A.LINK_READY(d)    same pin number on both sides
```

### Further pins on the transit node

| GPIO  | Use                                                |
|-------|----------------------------------------------------|
| 0, 1  | UART0 for debug output (1 MBaud, optional)         |
| 18-20 | SELECT per output (SET group of the router)        |
| 21    | `INT_DATA` -- internal link, **do not connect**    |
| 22    | `INT_STROBE` -- internal link, **do not connect**  |
| 25    | onboard LED, dummy side-set of the injector        |
| 26    | `INT_READY` -- internal link, **do not connect**   |
| 27    | `OUT_STROBE` (shared)                              |
| 28    | `OUT_DATA` (shared)                                |

The internal link connects input stages and router **inside the chip**
through the GPIO input synchronisation. The pins carry real levels and
must therefore not be connected anywhere.

### RUN line (cube reset)

- Source **GP22**, open drain (value fixed at 0, the direction is
  switched), to the RUN pins of all 15 other boards.
- The source is **not** on the line itself, otherwise it would reset
  itself as well.
- Pulse 20 ms (`RESET_PULSE_MS`). Slot 0 begins `SLOT_EPOCH_MS` = 8 s
  after the release (time for USB re-enumeration at the PC).
- Triggered by an `r` on the USB console of the source
  (`tools/cube reset`, automatically by `tools/bench` and
  `tools/longrun.py`).

Wiring: source GP22 (physical pin 29) to RUN (pin 30) of the 15 other
boards. In addition, a common ground connects all 16 boards.

### Power supply and USB

- All 16 boards are connected by USB to the measurement PC (several
  hubs, one of them externally powered). USB serves for power,
  flashing and recording at the same time.
- Ground was additionally distributed (last improved 2026-10-14);
  contact resistances of the jumper wires are mostly 1-8 ohms, wire
  length about 10 cm.
- Identification uses two tables:
  - `tools/boards.map` -- address -> flash serial number (running
    firmware).
  - `tools/ports.map` -- address -> USB port (BOOTSEL mode, where the
    serial number is **not** unique).

  **Plugging a board into another port invalidates `ports.map`.**

### Complete cable list

One line per edge, four wires plus ground. The physical pins of the
Pico are given in brackets. The list follows from the same rules as
the firmware (`packet.h`, `transit/node_net_pio.c`) and matches the build
plan the wiring was done from.

Two pitfalls when plugging:
- **READY** is the only wire that runs backwards, and it sits on the
  same GPIO number at both ends. A READY on DATA looks perfectly
  plausible on the breadboard.
- **SELECT** is the only asymmetric wire: at the sender GP18, GP19 or
  GP20 (index of the output), at the receiver the SELECT pin of its
  input dimension.

**Source -> level 1 (four edges, the source acknowledges every bit)**

| Edge | Dim. | DATA | STROBE | SELECT | READY (backwards) |
|-------|------|------|--------|--------|---------------------|
| `0000 -> 0001` | D0 | GP2 -> GP2 (4 -> 4) | GP3 -> GP3 (5 -> 5) | GP4 -> GP4 (6 -> 6) | GP5 <-> GP5 (7) |
| `0000 -> 0010` | D1 | GP6 -> GP6 (9 -> 9) | GP7 -> GP7 (10 -> 10) | GP8 -> GP8 (11 -> 11) | GP9 <-> GP9 (12) |
| `0000 -> 0100` | D2 | GP10 -> GP10 (14 -> 14) | GP11 -> GP11 (15 -> 15) | GP12 -> GP12 (16 -> 16) | GP13 <-> GP13 (17) |
| `0000 -> 1000` | D3 | GP14 -> GP14 (19 -> 19) | GP15 -> GP15 (20 -> 20) | GP16 -> GP16 (21 -> 21) | GP17 <-> GP17 (22) |

**Level 1 -> level 2 (twelve edges, router outputs from here on)**

| Edge | Dim. | DATA | STROBE | SELECT | READY (backwards) |
|-------|------|------|--------|--------|---------------------|
| `0001 -> 0011` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP18 -> GP8 (24 -> 11) | GP9 <-> GP9 (12) |
| `0001 -> 0101` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP19 -> GP12 (25 -> 16) | GP13 <-> GP13 (17) |
| `0001 -> 1001` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP20 -> GP16 (26 -> 21) | GP17 <-> GP17 (22) |
| `0010 -> 0011` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `0010 -> 0110` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP19 -> GP12 (25 -> 16) | GP13 <-> GP13 (17) |
| `0010 -> 1010` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP20 -> GP16 (26 -> 21) | GP17 <-> GP17 (22) |
| `0100 -> 0101` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `0100 -> 0110` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP19 -> GP8 (25 -> 11) | GP9 <-> GP9 (12) |
| `0100 -> 1100` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP20 -> GP16 (26 -> 21) | GP17 <-> GP17 (22) |
| `1000 -> 1001` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `1000 -> 1010` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP19 -> GP8 (25 -> 11) | GP9 <-> GP9 (12) |
| `1000 -> 1100` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP20 -> GP12 (26 -> 16) | GP13 <-> GP13 (17) |

**Level 2 -> level 3 (twelve edges)**

| Edge | Dim. | DATA | STROBE | SELECT | READY (backwards) |
|-------|------|------|--------|--------|---------------------|
| `0011 -> 0111` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP18 -> GP12 (24 -> 16) | GP13 <-> GP13 (17) |
| `0011 -> 1011` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP19 -> GP16 (25 -> 21) | GP17 <-> GP17 (22) |
| `0101 -> 0111` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP18 -> GP8 (24 -> 11) | GP9 <-> GP9 (12) |
| `0101 -> 1101` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP19 -> GP16 (25 -> 21) | GP17 <-> GP17 (22) |
| `0110 -> 0111` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `0110 -> 1110` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP19 -> GP16 (25 -> 21) | GP17 <-> GP17 (22) |
| `1001 -> 1011` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP18 -> GP8 (24 -> 11) | GP9 <-> GP9 (12) |
| `1001 -> 1101` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP19 -> GP12 (25 -> 16) | GP13 <-> GP13 (17) |
| `1010 -> 1011` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `1010 -> 1110` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP19 -> GP12 (25 -> 16) | GP13 <-> GP13 (17) |
| `1100 -> 1101` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `1100 -> 1110` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP19 -> GP8 (25 -> 11) | GP9 <-> GP9 (12) |


**Level 3 -> sink (four edges, only one output per node)**

| Edge | Dim. | DATA | STROBE | SELECT | READY (backwards) |
| `0111 -> 1111` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP18 -> GP16 (24 -> 21) | GP17 <-> GP17 (22) |
| `1011 -> 1111` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP18 -> GP12 (24 -> 16) | GP13 <-> GP13 (17) |
| `1101 -> 1111` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP18 -> GP8 (24 -> 11) | GP9 <-> GP9 (12) |
| `1110 -> 1111` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |

---

---

## 3. Link protocol

All links use the same line assignment (DATA, STROBE, SELECT, READY).
There are, however, **two forms of sending**, depending on who sends.

### 3.1 Packet frame

- `SELECT` frames a packet: high for its whole duration, low again
  afterwards. It is the only line that means exactly **one** receiver
  -- needed because transit nodes put DATA/STROBE out to all
  successors at the same time.
- `READY` is a **promise**: "I am in the receive loop and will not lose
  a bit". It only goes high once the receiver has seen SELECT and
  decided to receive (for transit nodes: and holds the arbitration
  token).
- Every packet has **exactly 32 bits** on every link, LSB first (the
  routing token MSB first, see 5.1).

### 3.2 Source -> transit: 4-phase handshake per bit (`link_tx.pio`)

```
sender                         receiver
SELECT=1
wait READY=1       <---------  READY=1  (ready for bit)
DATA=bit, STROBE=1 --------->  wait STROBE=1
                               read DATA, READY=0
wait READY=0       <---------
STROBE=0           --------->  wait STROBE=0
... 32x ...
SELECT=0
```

Fully interlocked: each side waits for an edge of the other, the pulse
width regulates itself. The bit count comes from the FIFO with every
packet (`count-1`, then the data word).

### 3.3 Transit -> successor: flow control per packet (`cube_router.pio`)

```
router                         input stage of the successor
SELECT_i=1
wait READY_i=1     <---------  READY=1 (token + SELECT seen)
per bit: DATA=bit, STROBE=1 for 4 cycles, then 0
... 32x, without per-bit acknowledgement ...
SELECT_i=0
```

The router waits **once** per packet for READY and then shifts with a
fixed 4-cycle strobe (`nop side 2 [3]`). The pace is set by the
internal link over which the bit comes in from its own input. The
receiver does acknowledge every bit (READY falls), but the router does
not look at it.

This form is needed because the shared bit loop for all outputs would
otherwise not fit into 32 instructions. It assumes that the receiver
samples every bit within the strobe width (see assumptions, section 9).

### 3.4 Internal link (input stage/injector -> router)

3-wire link (`INT_DATA`, `INT_STROBE`, `INT_READY`) with a handshake
per bit. The arbitrated stage shifts 32 packet bits plus 2 padding bits
(`RELAY_BITS` = 34). The router first reads 2 bits of token, then 32
bits of data, which it forwards or delivers locally.

### 3.5 Clock

`LINK_CLKDIV 1.0` (`common/link_config.h`), so all PIO SMs run at the
system clock (8 ns per cycle at 125 MHz). **All boards must have the
same value**, otherwise the fixed strobe falls below the sampling
threshold of the other side.

---

## 4. Node structure in PIO

### Transport layer (`common/net.h`, `CUBE_NET`)

The test modes move packets only through the functions `net_*()`;
which implementation sits underneath is chosen by the CMake option
`CUBE_NET`: `pio` (everything else in this section), `spi` (SPI
transport, below) or `spi-irq` (the same with forwarding by interrupt,
below). Each role
has its own part of the interface, because the roles differ in what
they can do:

| Role | Interface | Header / PIO implementation |
|---|---|---|
| source | `net_link_free(dim)`, `net_send(dim, word)`, `net_stop()` | `source_net.h` / `source_net_pio.c/.h` |
| transit | `net_receive(&word)`, `net_inject_full()`, `net_inject(word)`, `net_diag()` | `node_net.h` / `node_net_pio.c/.h` |
| sink | `net_receive(dim, &word)` | `sink_net.h` / `sink_net_pio.c/.h` |
| all | `net_init()`, `net_rearm()` | `net.h` |

The contract every implementation keeps (`net.h`):

- **Forwarding is the transport's business.** A transit node's mode
  only gets packets for LOCAL (and invalid tokens) and only injects its
  own; whether the PIO router forwards or a loop on the CPU, it does not
  notice.
- Words arrive in reading order (payload in the low bits), with the
  tokens consumed as in 5.1.
- Flow control instead of loss; order per sender-receiver pair is
  preserved.
- `net_rearm()` throws away everything inside the node and brings the
  lines into their idle state; only called when nothing is in flight.

The functions on the packet path are `static inline` in the
implementation's header, so the transport costs no call. What is not
transport stays on the board side: RUN line and console of the source
(`source_hw.c`), topology and output wiring of the transit nodes
(`node_hw.c/.h`). `net_diag()` is the word the reports carry as
`pc_error`/`pc_end`; for PIO it holds the program counters.

When the layer was split off (2026-11-12) the machine code on the
packet path stayed the same: in all 64 images of bench, workload, node
test and fault injection every function has the same size, and the
disassembly of `mode_run` only differs in addresses.

### SPI transport (`CUBE_NET=spi`)

The reference for the comparison (12.5): SPI mode 0 in PIO on **the
same wires and pins**, but forwarding by the CPU instead of the PIO
router.

| Line | SPI | Direction |
|---|---|---|
| DATA | MOSI | sender -> receiver |
| STROBE | SCK, idle low, sampled on the rising edge | sender -> receiver |
| SELECT | CS, **active high** (pull-down = not selected), frames one packet | sender -> receiver |
| READY | flow control: "free and room for a packet" -- an extension, SPI has none | receiver -> sender |

Per packet: the sender waits for READY, raises CS, clocks 32 bits LSB
first without acknowledgement, drops CS. The receiver drops READY as
soon as it sees CS and only raises it again once the packet is in its
FIFO and CS is low again -- the sender cannot see a stale READY.
After a packet the receiver starts the next one only at the next CS
edge, so an extra SCK edge costs only this packet. A missing edge, or a
packet started by a glitch on CS, is worse: the receiver waits for bits
with READY low, its sender waits for READY, and the link is blocked
until `net_rearm()` -- hence the glitch immunity below.

| Program | Where | Instructions |
|---|---|---:|
| `spi_slave` (`common/spi_link.pio`) | every input (sink, transit), own SM, full clock | 11 |
| `spi_source` (`common/spi_link.pio`) | source, one SM per output | 8 |
| `spi_master` (`transit/spi_master.pio`) | transit, ONE SM for all outputs: shared MOSI/SCK, CS per output, READY pin patched per output | 18 |

**SPI clock:** 8 SM cycles per SCK period, clock divider of the
senders `SPI_CLKDIV` (`link_config.h`, default 2.0): **7.8 MHz** at
125 MHz, below the limit of the RP2040's hardware SPI slave
(clk_peri/12). 32 bits take ~4.1 us; measured on a single path
**234k packets/s per link** (4.27 us per packet, 10.12). In the
workload that limits e-cube at `max`; balanced is limited by the
source's CPU (10.12).

**Glitch immunity.** The first version sampled every SCK edge as soon as
it came and changed DATA together with the falling SCK edge. On the
cube's cables that lost and misrouted packets at every load level
within minutes (first attempt of the 8 h comparison, 2026-11-12: 11 of
70 slots faulty, intact requests at the wrong node, a master blocked
for 1.35 s -- a receiver that had counted a stray edge waited for bits
that never came). Three changes, all inside the PIO programs, removed
it:

- the senders change DATA in the middle of the low phase, not on the
  SCK edge (one `nop` more in the bit loop, same period);
- after each detected SCK edge the receiver ignores SCK for three
  cycles (`[2]` on `in` and on `wait 0`), so ringing is not counted as
  another edge;
- the receiver confirms CS five cycles after its rising edge
  (`jmp pin`, JMP PIN = SELECT) before it starts a packet.

At `SPI_CLKDIV` 2 the receiver's bit loop leaves 3 cycles of margin
per SCK period; smaller dividers do not fit.

**Forwarding on core 0, in `net_receive()`.** The transit node reads a
word from a receiver, takes its token (MSB first in bits 0-1) and
either returns it to the mode (LOCAL or an invalid token, as with the
PIO router, then `word >> 2`) or hands it to the master with the
**output index in place of the token**: `OUT PC, 2` jumps into the
jump table, the 30 bits after the token go out, followed by the two
zeros that move into the OSR. Because the modes call `net_receive()` in
every pass of their loop, forwarding costs the CPU the application runs
on -- exactly the overhead o (LogP, 12.4) the comparison is about.
`net_receive()` and `net_inject()` run from RAM.

Flow control: if the master's FIFO is full, the word waits per input
(`held`) and that input is not read further; its receiver fills its
FIFO, stops in front of `PUSH` with READY low, and the sender in front
of it waits. Inputs are served round robin. An injected packet with
LOCAL token is looped back once (`net_loop_full`).

Queue depths as with PIO: at most two packets per output at the source
(`net_link_free()`), four words per receiver and in the master.
`net_diag()` has the same layout (PCs of the receivers, master PC at
bits 24-29, bit 30 = a word is held back). The `VERSION` line carries
`net=spi`. Fault injection (`CUBE_FAULT`) is not available: its READY
condition describes the PIO input stage.

**Forwarding by interrupt (`CUBE_NET=spi-irq`).** Same wires, PIO
programs, source and sink as `spi`; only the transit nodes forward in
interrupt handlers instead of in `net_receive()` (`NET_SPI_IRQ`, shared
setup in `node_net_spi.c`):

- `PIO0_IRQ_0` = "RX FIFO not empty" of the receivers, one source per
  input. The handler empties the FIFOs round robin: LOCAL words into a
  ring buffer (256 words) for the mode, all others to the master.
- Master FIFO full: the word waits in `held[i]`, the source of input i
  is switched off (the input is no longer read -- flow control as with
  polling), and `PIO1_IRQ_0` = "TX FIFO not full" of the master is
  switched on. Its handler hands over the held words, switches their
  inputs on again, then an injected packet that waited, and switches
  itself off.
- Ring buffer full (the mode does not fetch): the word waits in
  `held[i]` as well; `net_receive()` sees that and calls
  `net_ring_refill()`, which moves it into the ring and switches the
  input on again.
- `net_receive()` only takes words out of the ring and is `static
  inline` in `node_net_spi.h` (ring state `net_ring` in the header, the
  rare refill a function in RAM); `net_inject()` puts
  into the master or, if it is full, into one waiting slot
  (`net_inject_full()` = that slot is taken). The mode changes shared
  state only with interrupts off. Both handlers run from RAM.

The `VERSION` line carries `net=spi-irq`.

### Source (`0000`)

- PIO0, 4 SMs with `link_tx`, one per dimension. No shared resource, no
  arbitration.
- The CPU consumes the first routing token itself (it chooses the link
  after all) and shifts the word right by 2 bits.
- Core 1 takes care of output and console (`r` = cube reset).

### Transit node

```
         input D_a ─► input stage   ─┐
         input D_b ─► input stage   ─┤   token ring (PIO0, 4 SMs)
            CPU    ─► injector      ─┤──► internal link ──► router (PIO1)
  (free)           ─► injector      ─┘                      │
                                              ┌─────────────┼───────────┐
                                           output i      output j     LOCAL
                                        (DATA/STROBE shared,          -> RX FIFO
                                         SELECT_i own)                -> CPU
```

| Block | Content                                      | Instructions  |
|-------|----------------------------------------------|--------------:|
| PIO0  | k input stages + (4-k) injectors, ring       | 24 + 7 = 31/32|
| PIO1  | router                                       |         32/32 |

**Token ring:** the four SMs in PIO0 pass a single IRQ flag round
(`wait 1 irq 0 rel` / `irq set 1 rel`). Only whoever holds the token
may use the internal link. A stage without work (SELECT low or FIFO
empty) passes it on immediately. A stage with a packet holds it **for
reception and forwarding** of the whole packet.

**Injector:** takes part in the ring like an input stage, but takes its
packet from the CPU's TX FIFO (`mov x, status` instead of a blocking
`pull`). It shares the relay part with the input stage; the CPU patches
the jump address at run time. Free ring slots get this program too;
when not fed, it is a plain token passer. Injection goes through the SM
with index `input_count`.

**Router:** reads 2 bits of token, jumps via `out pc, 2` into a
4-entry jump table and forwards or delivers locally (`push block`,
backpressure when the FIFO is full). The CPU patches the jump table and
the READY GPIO numbers in the `wait` instructions from the node address
before loading -- **one image for all 14 transit nodes**. Invalid
tokens point to LOCAL, so that the 32 bits are still consumed and the
framing is preserved.

### Sink (`1111`)

PIO0, 4 SMs with `link_rx`, one per input, each with its own FIFO. No
arbitration; the CPU reads them in turn.

### Rearm (`net_rearm`)

At the start of every slot each node sets up all SMs anew: disable,
clear FIFOs, restart, pins to idle, set the entry point, **clear all
eight PIO0 IRQ flags**, set exactly one token, start again.
This is safe because nobody sends in the guard window before it.

The rearm is part of the measurement framework, not of the network: it
cleans up what a fault left behind (shifted framing, a state machine
waiting for a strobe that never comes), so that every slot is a
measurement of its own. With `CUBE_REARM=OFF` it only happens once, at
the end of the lead time after a cube reset (`slot_rearm_due()` in
`slot.h`). Then the state machines run on across slot boundaries, and a
long run shows whether a fault stays within its slot or carries over
into the next ones (8.6). The rearm after the lead time stays, because
the boards do not boot at exactly the same moment and a booting board
can send glitches into a neighbour that is already running.

### Fault injection (`transit/fault.h`, `CUBE_FAULT`)

To see what a framing fault does, without waiting for one at ~1e-9 per
packet, one transit node can produce it itself. With
`CUBE_FAULT=0100:extra:4` node `0100` inverts its output strobe on the
pad (IO_BANK0 `OUTOVER`) for a few cycles in the middle of the send
window of every 4th slot (slot numbers 0, 4, 8, ... since the reset).
The override acts behind the PIO; the router state machine does not
notice anything. The receiver sees a pulse as wide as a real strobe
and shifts in one bit that was never sent: from then on it is one bit
ahead of the sender (`extra`, +1 bit).

All outputs of a transit node share one strobe pin (GPIO 27), so the
pulse hits the receiver whose SELECT is set at that moment -- if that
receiver is waiting for a strobe right then. Its READY line shows it:
the input stage holds READY high exactly while it waits for the next
strobe. With SELECT set but READY low the router is still waiting for
the receiver, and the pulse goes unnoticed, just as without SELECT. In
the first runs only 2 of 6 pulses with SELECT set had an effect.

From the moment of the fault on, the node therefore waits up to 5 ms
(`FAULT_WAIT_US`) for an output with SELECT and READY both high and
pulses right then; check and pulse run with interrupts off. If no
receiver gets ready, it pulses anyway when the time is up. With the
condition 83 of 111 pulses had an effect (75 %, before: 37-39 % of the
pulses with SELECT set); every pulse found a ready receiver. The
`WLNODE` line of the node carries `fault=1`, the SELECT lines
(`fault_sel`) and `fault_ready=1|0`. The node only changes a pin it
drives anyway, so there is never a second driver on the line.

Only in the workload; all other nodes and builds without the option are
unchanged (same machine code). The `VERSION` line carries
`fault=0100:extra:4`. Analysis: `longrun.py --fault` (8.6).

---

## 5. Packets and routing

### 5.1 Node-relative token

2 bits per hop are not enough for 4 dimensions **plus** LOCAL, but
they are enough for the targets of a single node: at most 3 outputs +
LOCAL. The token therefore indexes the target list of **this** node:
the dimensions with address bit 0 in ascending order, then LOCAL.

| Node   | Outputs    | Token 0 | 1  | 2     | 3     |
|--------|------------|---------|----|-------|-------|
| 0000   | D0-D3      | D0      | D1 | D2    | D3    |
| 0001   | D1,D2,D3   | D1      | D2 | D3    | LOCAL |
| 0011   | D2,D3      | D2      | D3 | LOCAL | (LOCAL) |
| 0111   | D3         | D3      | LOCAL | (LOCAL) | (LOCAL) |

The token travels **MSB first** (`reverse_token()`): the router's ISR
shifts right, and it reads the ISR bit-reversed (`mov osr, ::isr`), so
the two token bits land in the low bits with the first one on top.
Every node consumes 2 bits and appends 2 zeros at the back; the
payload moves forward by one slot per hop. Locally delivered packets
arrive at the CPU in reading order (first bit received at bit 0); up
to 2026-11-19 the ISR shifted left and the CPU reversed every local
word in software (`reverse32()`, 10.11).

The sink has no router and consumes **no** token.

### 5.2 Packet formats

**Single-path benchmark** -- always four token slots:

```
[T0:2][T1:2][T2:2][T3:2][MARKER:4][COUNTER:20]
MARKER = address of the sender, COUNTER starts at 0 in every slot
```

**Workload** -- compact: exactly as many token slots as are consumed,
the payload at the target **always sits at bit 0** (otherwise the sink
would have to know the hop count before it can read the marker):

```
[tokens...][ADDRESS:4][KIND:1][NUMBER:19]
request:   ADDRESS = target node,       KIND = 1
response:  ADDRESS = responding node,   KIND = 0, NUMBER = that of the request
```

**Node test:**

```
[tokens...][KIND:2][INPUT:2][OUTPUT:2][NUMBER:18]
KIND 0 = local at X, 1 = through X to the sink, 2 = injected by X
```

### 5.3 Routing

- **Source routing, static.** The sender sets all tokens, routers do
  not decide anything themselves.
- **e-cube**: set bits in ascending order.
- **balanced**: tables `wl_bal_req` / `wl_bal_resp` in `workload.h`
  (generated by local search against the capacity model).
  `tools/analyze_workload.py` reads them directly from the file.
- Request (`0000 -> X`, popcount(X) hops) plus response
  (`X -> 1111`, 4-popcount(X) hops) are **always exactly 4 edges**.

---

## 6. Common time base and slots

- All 15 nodes leave reset together through the RUN line;
  `time_us_64()` is thus a common clock. The source remembers t0 when
  it releases the line.
- The schedule is pure arithmetic: clock -> slot -> configuration.
  From that every node knows by itself what it has to do in the slot.

```
|<-- START 100 ms -->|<----- send 1500 ms ----->|<-- GUARD 400 ms -->|
        rearm              measurement window           drain
```

| Constant         | Value   | File       |
|------------------|---------|------------|
| `SLOT_MS`        | 2000    | `slot.h`   |
| `SLOT_START_MS`  | 100     | `slot.h`   |
| `SLOT_GUARD_MS`  | 400     | `slot.h`   |
| `SLOT_EPOCH_MS`  | 8000    | `slot.h`, lead time after reset for the host |

All can be overridden via `#ifndef`. `tools/bench` and
`tools/longrun.py` read them from `slot.h`.

`slot_pos()` gives the slot number, `slot_window()` the boundaries of
the slot as absolute points in time. These are computed once per slot,
because the Cortex-M0+ has no divider; the loops then only do a
comparison (`slot_sending()`).

---

## 7. Tests

Which test runs is decided by the firmware at compile time. **All 16
boards must be built and flashed with the same options** -- each one
derives the schedule independently; a board in the wrong mode shows no
error, only emptiness.

Every firmware has one file per mode, `mode_bench.c`,
`mode_workload.c`, `mode_nodetest.c`; `cube_firmware()` in
`CMakeLists.txt` only links the one of the selected mode. The modes
move packets only through the transport layer (`net_*()`, 4) and the
board headers (`source_hw.h`, `node_hw.h`, `sink_hw.h`), and hand their
slot reports to core 1 through `report.h`.

**Firmware identification.** At configure time CMake determines the
commit (`git describe --always --dirty`; `-dirty` means: built with
uncommitted changes) and the test mode options. Every firmware writes
both into its log as a line before its first slot report after every
start or reset, and then with every 32nd report (the repetition
replaces lines that get lost while a USB port reconnects):

```
VERSION node=0110 commit=1ea0af9 mode=workload targets=0x7FFE route=both rot=0
```

The analyses and `longrun.py` print the identification and warn if not
all boards report the same state. After every commit CMake
reconfigures by itself on the next build, so that the identification
does not go stale.

Precedence in `cube_firmware()`: `CUBE_NODETEST` -> `CUBE_WORKLOAD` ->
single-path benchmark (default if nothing is set).

### 7.1 CMake options

| Option                  | Default   | Effect |
|-------------------------|-----------|--------|
| `CUBE_WORKLOAD`         | `OFF`     | workload request -> response |
| `CUBE_WL_ROT`           | `0`       | rotate the dimensions by 0..3 (symmetry test) |
| `CUBE_WL_TARGETS`       | `0x7FFE`  | targets of the requests as a bit mask over the address |
| `CUBE_WL_ECUBE_ONLY`    | `OFF`     | e-cube only |
| `CUBE_WL_BALANCED_ONLY` | `OFF`     | balanced table only |
| `CUBE_NODETEST`         | empty     | node test: address (`1110`), `all`, or empty = off |
| `CUBE_REARM`            | `ON`      | rearm the state machines at every slot boundary; `OFF` only after the lead time (4, rearm). The `VERSION` line then carries `rearm=off` |
| `CUBE_FAULT`            | empty     | workload: fault injection `node:extra:every`, e.g. `0100:extra:4` (4, fault injection). The `VERSION` line then carries `fault=...` |
| `CUBE_NET`              | `pio`     | transport layer (4): `pio`, `spi` (SPI transport, 4) or `spi-irq` (SPI with forwarding by interrupt, 4). Appears in the `VERSION` line as `net=...` if not `pio`; not together with `CUBE_FAULT` |
| `CUBE_CPULOAD`          | `OFF`     | workload: CPU load meter of core 0 (7.3). The `VERSION` line then carries `cpuload=on`, the slot reports `loops_send/quiet/noirq` |
| `CUBE_CYCLES`           | `OFF`     | workload: cycle accounting of core 0 on the transit nodes (7.3). The `VERSION` line then carries `cycles=on`, `WLNODE` the `cyc_*` and `net_*` fields |
| `CUBE_WL_CURVE`         | `OFF`     | workload: level plan for load curves, 194 levels instead of 12 (7.3). The `VERSION` line then carries `levels=curve` |
| `CUBE_CYCLES_PASS`      | `OFF`     | workload, only with `CUBE_CYCLES=ON`: time whole passes of the main loop by kind instead of the transport calls (7.3). The `VERSION` line then carries `cycles=pass`, `WLNODE` also `cyc_pass`, `cyc_pass_w`, `cyc_bnd` |
| `CUBE_LOG_USB`          | `ON`      | debug output over USB CDC |
| `CUBE_LOG_UART`         | `ON`      | debug output over UART0 (GP0/GP1) |
| `CUBE_LOG_BAUD`         | `1000000` | baud rate of the UART output |

> **Caution, CMake cache:** options stay in the cache. When switching
> the test, set all relevant options **explicitly**, e.g.
> `-DCUBE_NODETEST=` when switching back to the workload.

Building and putting it on all 16 boards works in one step
(`tools/firmware.py`, see 8.4). It always sets all options explicitly,
so the cache trap above cannot strike:

```bash
python3 tools/firmware.py deploy                            # single-path benchmark
python3 tools/firmware.py deploy --workload                 # workload
python3 tools/firmware.py deploy --workload --targets 0x1800 --route e-cube
python3 tools/firmware.py deploy --nodetest 1110            # node test
```

Build only: `firmware.py build ...`, flash only: `firmware.py flash
[all|ADDR ...]`. Images: `build/source/cube_source.uf2`,
`build/sink/cube_sink.uf2`, `build/transit/cube_transit_XXXX.uf2`.
The node test and the long-run test build and flash by themselves
(`tools/bench node`, `tools/longrun.py --flash`).

### 7.2 Single-path benchmark (default)

Measures each of the **152 directed paths** on its own, without
foreign traffic. A path is a start node plus an *order* of dimensions:
`0001 -> 0011 -> 0111` and `0001 -> 0101 -> 0111` connect the same
nodes over different edges and are different objects of measurement.

| Start node      | free dim. | Paths                  |
|-----------------|----------:|-----------------------:|
| `0000`          |         4 | `4+12+24+24` = **64**  |
| each 1 bit (x4) |         3 | `3+6+6` = 15 -> **60** |
| each 2 bits (x6)|         2 | `2+2` = 4 -> **24**    |
| each 3 bits (x4)|         1 | 1 -> **4**             |
|                 |           | **152**                |

This includes the 24 routes source -> sink, and each of the 32 edges
occurs. One slot = one path, one pass = 152 x 2 s = 304 s.

- The sender injects as fast as the link accepts.
- The receiver counts received, sent (= highest counter + 1), gaps and
  the first number. `first=0` means: the stream began without a gap,
  whatever is missing was lost on the way. Anything else means the
  receiver missed the start of the slot -- a synchronisation problem,
  not a transmission one.
- Every other node reports intercepted foreign traffic together with
  the sender marker.

```
BENCH      slot=41 pass=0 from=0000 to=1111 path=0000>0010>0011>0111>1111
           hops=4 received=83112 sent=83112 gaps=0 first=0
BENCHTX    slot=41 ... sent=83112 full=1808389 loops=1920724
BENCHSTRAY slot=41 node=1001 path=... n=17 markers=0010
```

`full` counts how often the send FIFO was full. If `full` is close to
`loops`, the **link** is the bottleneck -- as it should be. If `full`
stays small, the CPU did not keep up, and the measured rate is not that
of the network; the analysis then warns. Exception: a sender whose
passes are not much shorter than a packet takes on the link (transit
with the polling SPI transport, a few hundred cycles per pass against
534 per packet)
finds room in most passes and still keeps the link busy -- then the
rate equals that of the other paths (10.12).

Usage: build and flash the firmware without options, then
`tools/bench run [passes]`. Analysis -> `benchmark.csv`, slot mapping
with `tools/bench plan`.

**Pitfalls of the analysis:**
- Before the reset the clocks do not run in sync; such lines would look
  like foreign traffic. `tools/bench` therefore discards everything up
  to 5 s after the reset.
- A path can only be measured if its **target** is recording. If a
  board is not on USB, its measurements are missing; the script says
  which.

### 7.3 Workload (`CUBE_WORKLOAD=ON`)

The source sends requests (Poisson spacing) to randomly chosen targets
from `CUBE_WL_TARGETS`. Every node responds to the sink after a
uniformly distributed processing time 0..`WL_DELAY_MAX_US` (100 us),
**in the order of the requests**.

| Parameter         | Value | Meaning |
|-------------------|-------|---------|
| `WL_LEVELS`       | 12    | load levels: 10k, 20k, 40k, 60k, 80k, 100k, 120k, 140k, 160k, 200k, 250k requests/s, 0 = as fast as possible |
| `WL_LEVELS` with `CUBE_WL_CURVE` | 194 | level plan for load curves: 1k to 150k in steps of 1k, 160k to 580k in steps of 10k, max (`wl_rate()`) |
| `WL_STRATEGIES`   | 2     | e-cube, balanced (interleaved, not one after the other) |
| `WL_SLOTS`        | 24 (388) | one pass = 48 s (with `CUBE_WL_CURVE` 776 s) |
| `WL_DELAY_MAX_US` | 100   | maximum processing time |
| `WL_QUEUE`        | 256   | open requests per node, overflow = `dropped` |

The source blocks per link (head of line): if the FIFO of the chosen
link is full, the next request waits. This is reported as `full` and
`backlog_us`.

Triple bookkeeping per slot:
- `WLTX` (source): offered, sent, full, backlog, per target.
- `WLNODE` (node): requests, gaps, first number, responses, dropped,
  open, waiting time (mean/max), queue length, stray, stray targets.
  On errors also `first_error_us`, the raw word and the PCs of all SMs
  (6 bits per SM, router in bits 24-29).
- `WLRX` (sink): responses per node, gaps, first numbers, arrivals per
  input, stray.

Analysis -> load curves per strategy, table per node at full load,
error events, `workload.csv`.

**CPU load meter (`CUBE_CPULOAD=ON`, `common/cpuload.h`).** How much of
core 0 the network takes, on every board and at every load level. The
main loop of every workload mode polls; a pass with nothing to do
always costs the same time p, and every piece of work -- forwarding,
answering, an interrupt -- makes its pass longer by exactly that work.
In a window of length T with work W the loop makes (T - W) / p passes,
so

    W / T = 1 - passes/s under load / passes/s at idle

without knowing p and without a timer around every piece of work. Core
0 counts its passes in three windows of every slot:

| Window | Position in the slot | Length | Network |
|---|---|---:|---|
| `loops_send` | send window | 1500 ms | under load |
| `loops_quiet` | 100 ms after the end of sending | 240 ms | empty |
| `loops_noirq` | 50 ms before the slot boundary, **interrupts off** | 40 ms | empty |

- network load = 1 - (send / 1500 ms) / (quiet / 240 ms)
- interrupt share at idle = 1 - (quiet / 240 ms) / (noirq / 40 ms):
  what USB and the timer cost core 0 when nothing happens
  (`stdio_init_all()` runs on core 0, so do its interrupts).

Both references lie in the same slot as the measurement, so drift or a
slower USB port cancel out. Interrupts are on again 10 ms before the
boundary; core 1 prints its report right after it. Cost: one compare
and one increment per pass, the same in every window.

Limits:
- **The source** has a different idle pass in the send window (it
  checks its Poisson clock) than in the quiet window. Its value carries
  an offset of about 31 % (SPI, 10.7) and is only good for differences
  between levels.
- **Where the CPU is the bottleneck, the meter costs throughput**: a
  few cycles per pass (10.7).
- Work that does not run on core 0 (PIO, core 1) does not appear.

**Cycle accounting (`CUBE_CYCLES=ON`, `common/cycles.h`).** Where the
cycles of core 0 go on a transit node, counted directly in cycles of
the system clock -- the 1:1 comparison of the transports that the meter
above cannot give (it hides the constant cost of a pass). SysTick runs
from the processor clock as a 24-bit down counter.

- **Every interrupt of core 0:** after `net_init()` every vector in the
  RAM vector table that has a handler is bent to `cycles_shim()`. It
  reads SysTick, calls the original handler, reads again and adds count
  and cycles per IRQ number. Nested interrupts are taken out of the
  handler they preempted. `cyc_steal` is the time all interrupts took
  from the main loop, entry, exit and shim included.
- **The transport calls of the mode:** `net_receive()` with a word
  (`cyc_rx`), without one (`cyc_miss`: the cost of an idle pass for the
  transport) and `net_inject()` (`cyc_inj`), each as count and cycles.
  Interrupts inside the timed stretch are taken out again.
- **Words of the SPI transports:** `net_fwd` forwarded, `net_local`
  delivered locally, counted by the transport (PIO: `-`, the router
  forwards without the CPU).
- **XIP cache:** `xip_acc`/`xip_hit`, accesses and hits of the flash
  cache in the slot (both cores and DMA together; cleared at every slot
  boundary).
- **Calibration** at the start, in every report as
  `cyc_cal=rd,rt,rtr,rts,ge,base,baser`: an empty timed call (`rd`), an
  empty interrupt seen from the thread in flash and in RAM (`rt`,
  `rtr`: entry + return + exit, measured as the difference of the same
  instructions with and without triggering it), the same through the
  shim (`rts`) and what the shim measures for it (`ge`).
  `tools/analyze_cycles.py` subtracts the offsets: a timed call costs
  cycles - n * rd, n interrupts cost n * rt + handler cycles - n * ge.

**Pass timing (`CUBE_CYCLES_PASS=ON`).** Instead of the transport
calls the mode times every pass of its main loop as a whole and books
it into one of 12 kinds: words fetched (0, 1, 2+) times what the
response queue did (empty; a response waits but is not due yet; due,
but the injector is full; injected). Interrupts inside a pass are
taken out as above. The pass at a slot boundary (report handover) is
booked separately (`cyc_bnd`); `cyc_pass_w` counts the words of the
2+ passes. Every cycle of core 0 in the slot is then in a pass, in an
interrupt or in the few instructions between two passes (jump back,
half of the measurement), and `tools/analyze_passes.py` checks that
this gap stays small and constant. Interrupts are still timed by the
shim; the transport calls are not timed separately in this build
(`cyc_rx`/`cyc_miss`/`cyc_inj` stay 0).

Limits:
- **The shim costs ~107 cycles per interrupt** (`rts - rt`) that the
  real firmware does not have. They are taken out of the figures, but at
  the busiest nodes they slow the main loop down a little.
- Only the transit nodes; source and sink are not instrumented.
- Only core 0. Core 1 prints the reports; its USB traffic shows up as
  USB interrupts on core 0, because `stdio_init_all()` ran there.

### 7.4 Node test (`CUBE_NODETEST=<addr>|all`)

Tests a node X in isolation under full load. Every input of X gets its
own feed stream from the source, all at the same time. The routes are
**node-disjoint** (cyclic construction: input b0 over b1, b2, then b0
and so on), as are the egress routes to the sink over the zero bits.
So whatever goes wrong goes wrong at X or on its edges.

Configurations per DUT:

| Axis         | Values |
|--------------|--------|
| inputs       | each on its own, then all together (with >1 input) |
| local share  | 0 %, 50 %, 100 % |
| inject       | off, on |

`all` = 14 DUTs one after the other, 228 slots per pass.

Output: `NTTX` (source per stream), `NTDUT` (DUT: received locally,
injected), `NTSTRAY` (misdelivery to nodes not involved), `NTRX` (sink
per stream, also checks the arrival input).

---

## 8. Tools

All scripts are in `tools/` and find the project directory by
themselves.

### 8.1 `tools/bench` -- recording and analysis

| Command                             | Effect |
|-------------------------------------|--------|
| `bench run [n] [dir]`               | single-path benchmark, n passes (default 1) |
| `bench workload [n] [dir]`          | workload, n passes (default 5) |
| `bench node <addr\|all> [n]`        | node test: **build, flash all 16**, measure (default 5) |
| `bench analyze <dir>`               | recognises the mode from the log lines and analyzes |
| `bench plan [from] [to]`            | which slot is which path |

Environment variable `NO_FLASH=1` -- with `node` only build, do not
flash (the boards already carry the matching firmware).

Course of a run:
1. For **every** board from `boards.map` a reader starts, bound to the
   serial number (`/dev/serial/by-id/...`), with automatic
   reconnection.
2. `r` to the source -> cube reset, common clock.
3. 5 s later all logs are truncated (before that the clocks do not run
   in sync).
4. When it is over: analysis. Output under `measurements/<date>`,
   `measurements/workload-<date>` or `measurements/node-<addr>-<date>`.

`run` and `workload` assume that the boards carry the matching
firmware (`firmware.py deploy` or `deploy --workload`).

### 8.2 `tools/cube` -- boards with running firmware

| Command                    | Effect |
|----------------------------|--------|
| `cube list`                | connected boards, compared with `boards.map`, new ones are recorded |
| `cube read <addr> [secs]`  | read along on a node's console (default 8 s) |
| `cube flash <addr> [ser]`  | flash one board (through `firmware.py`); forced with a serial number |
| `cube reset`               | cube reset through the source |

### 8.3 `tools/bootsel` -- boards in BOOTSEL mode

| Command                     | Effect |
|-----------------------------|--------|
| `bootsel list`              | state per port from `ports.map` |
| `bootsel flash <addr> <uf2>`| flash one board with any image |
| `bootsel erase-all`         | erase all with `tools/flash_nuke.uf2` (GPIOs high impedance afterwards) |
| `bootsel flash-all`         | all with the current build, then a check with `cube list` |

Flashing goes through `firmware.py` here too; `bootsel` is just a
convenient shorthand.

### 8.4 `tools/firmware.py` -- building and safe flashing

The **only** way to build firmware and put it on boards; all other
tools call it.

| Command | Effect |
|---|---|
| `firmware.py build [options]` | build, all CMake options set explicitly |
| `firmware.py flash [all\|ADDR ...]` | flash boards with the current build |
| `firmware.py flash --uf2 FILE ADDR ...` | a particular image, e.g. `tools/flash_nuke.uf2` |
| `firmware.py flash --ser SER --force ADDR` | deliberately one particular board, without checking the product name |
| `firmware.py deploy [options]` | build and flash all 16 |

Options: `--workload`, `--nodetest ADDR|all`, `--targets MASK`,
`--route both|e-cube|balanced`, `--rot N`, `--no-rearm`
(`CUBE_REARM=OFF`), `--fault NODE:extra:N` (`CUBE_FAULT`), `--net pio|spi|spi-irq`
(`CUBE_NET`), `--cpuload` (`CUBE_CPULOAD=ON`), `--cycles [calls|passes]`
(`CUBE_CYCLES=ON`, with `passes` also `CUBE_CYCLES_PASS=ON`), `--curve`
(`CUBE_WL_CURVE=ON`).

After the source (flashed last) has started, it resets the cube; every
node then has to come onto USB anew. A node that is still on USB but
did not restart did not see the RUN pulse (section 2); flashing then
fails with "did not restart (RUN line?)" instead of starting a run in
which the nodes' clocks do not match the source's (2026-11-20).

**`picotool load` is not used.** An aborted write left half images on
`0011` and `0100`, with which the boards no longer got as far as USB
(rescue only by flash_nuke by hand).

**First, `ports.map` is checked against reality.** For every board
running firmware, the USB port follows from its serial number. If one
entry does not match, nothing is flashed. On 2026-11-10 the USB cables
of source and sink had been swapped: the sink went into BOOTSEL on the
source's port, and the source image landed on the sink -- whose inputs
then drove against the outputs of four transit nodes for several
minutes, until it was reflashed. For the same reason a BOOTSEL drive on
a board's port is only accepted if that board is not at the same time
on USB with firmware.

Procedure per board:

1. Find the board by its flash serial number; the USB product name has
   to match the address.
2. Send it into BOOTSEL mode: briefly set the USB console to **1200
   baud** (the Pico SDK then starts the boot ROM). This hits exactly
   this board. `picotool reboot -u -f` only as a fallback -- in its
   second step it looks for the board by the boot ROM serial number,
   and that is the same for several boards.
3. Assign the BOOTSEL drive by its USB port (`ports.map`); without
   `ports.map` there may only be one BOOTSEL device.
4. Wait for the drive and mount it. The block device only appears
   ~1 s after the mode change, udisks accepts it a little later still;
   the desktop often mounts it by itself.
5. Copy the UF2. The boot ROM only starts once all blocks are there;
   an aborted copy leaves the board in BOOTSEL mode.
6. Wait until the board is back with its serial number and the right
   product name (after flash_nuke: in BOOTSEL mode again).

**The source is always flashed last.** After starting it resets the
cube over the RUN line -- as soon as it has a console, at the latest
after 8 s. A node that is in BOOTSEL mode at that moment starts its old
firmware. That was the reason why `0010` (three boards after the
source) regularly failed when flashing all boards. After the source,
`firmware.py` briefly opens its console so that the reset comes right
away, and waits until all nodes are back. If a board still leaves
BOOTSEL mode early, its procedure starts over.

Flashing all 16 boards takes about 90 s.

### 8.5 Mapping tables

| File                      | Content |
|---------------------------|---------|
| `tools/boards.map`        | address -> flash serial number |
| `tools/ports.map`         | address -> USB port (sysfs path, e.g. `1-2.3`) |
| `tools/boards.retired`    | replaced boards with reason |

All three depend on the physical setup and are **not versioned**. The
repository has templates (`tools/boards.map.example`,
`tools/ports.map.example`): one address and value per line, separated
by a space, without comments. Setup:

- `boards.map`: plug in boards with any cube firmware,
  `tools/cube list` enters them. The serial number comes from the
  flash chip and stays the same when reflashing.
- `ports.map`: the sysfs port per board, e.g. from
  `ls -l /dev/serial/by-id/` and `udevadm info`. Whoever plugs a board
  elsewhere has to adjust the line.

### 8.6 `tools/longrun.py` -- long-run test overnight

Runs the workload (all load levels, both routings, random processing
time) endlessly, analyzes every slot right away and resets the cube by
itself on disturbances.

```bash
systemd-inhibit --what=sleep:idle python3 tools/longrun.py
```

| Option             | Default  | Effect |
|--------------------|----------|--------|
| `--hours H`        | 0        | planned duration, 0 = until Ctrl+C |
| `--error-reset N`  | 2        | reset after N faulty slots in a row; with `--fault` 3 * N |
| `--max-epoch MIN`  | 30       | scheduled reset (precaution against drift) |
| `--max-skew-ms`    | 75       | largest span of the slot boundaries of all boards |
| `--flash`          | off      | build the workload firmware first and flash all boards |
| `--targets MASK`   | `0x7FFE` | targets of the requests, checked against the firmware |
| `--route R`        | `both`   | `both`, `e-cube` or `balanced`, also checked |
| `--no-rearm`       | off      | firmware with `CUBE_REARM=OFF`, built so with `--flash`, otherwise checked against the `VERSION` lines |
| `--fault SPEC`     | off      | firmware with `CUBE_FAULT=SPEC`, e.g. `0100:extra:4`, built or checked like `--no-rearm` |
| `--net pio\|spi\|spi-irq` | `pio` | transport layer (`CUBE_NET`), built or checked like `--no-rearm`; the report names it under settings |
| `--cpuload`        | off      | firmware with the CPU load meter (`CUBE_CPULOAD`, 7.3), built or checked like `--no-rearm`; the report gets a section "CPU load of core 0" per level and per board |
| `--curve`          | off      | firmware with the level plan for load curves (`CUBE_WL_CURVE`, 7.3), built or checked like `--no-rearm`; set `--max-epoch` to a whole number of passes plus the lead time (2 passes: 26.1), so that every level is measured equally often |
| `--cycles [calls\|passes]` | off | firmware with the cycle accounting (`CUBE_CYCLES`, 7.3; `passes`: by pass of the main loop, `CUBE_CYCLES_PASS`), built or checked like `--no-rearm`; writes `cycles.csv` |
| `--dir DIR`        | `measurements/longrun-<date>` | output |

Reset triggers:
- N faulty slots in a row
- a node delivers no report for 6 slots (a mute USB port is
  reconnected first after 5 s)
- the source is silent
- a board restarts unexpectedly or vanishes from USB
- the clock skew gets too large
- the epoch has expired

If the source does not confirm the reset, it is restarted with
picotool.

Output:
- `report.md` -- everything at a glance, rewritten after every slot
- `events.log`
- `slots.csv`
- `cpuload.csv` -- with `--cpuload`: per board and slot the three counts,
  network load and interrupt share
- `cycles.csv` -- with `--cycles`: per transit node and slot the raw
  fields of the cycle accounting, evaluated by `tools/analyze_cycles.py`
  (`--cycles passes`: `tools/analyze_passes.py`)
- `raw/XXXX.log` -- raw lines with epoch and time

Runs of the earlier German version (`bericht.md`, `ereignisse.log`,
`roh/`, German columns in `slots.csv`) can still be analyzed.

**Fault injection:** with `--fault` the report gets a section of its
own. Every slot with a pulse opens a *chain*: the number of faulty
slots in a row from the pulse on. 0 = the pulse went unnoticed (e.g. no
packet under way), 1 = the fault stayed within its slot, more = it
carried over into the following slots. A chain still faulty at the
next pulse or a reset is counted separately; faulty slots outside a
chain count as spontaneous. `slots.csv` has a column `fault` with the
SELECT lines at the pulse, plus `ready` if the receiver was waiting for
a strobe. Example, with and without rearm:

```bash
python3 tools/longrun.py --flash --targets 0x1800 --route e-cube --fault 0100:extra:4 --hours 1 --dir measurements/fault-rearm-on
python3 tools/longrun.py --flash --targets 0x1800 --route e-cube --fault 0100:extra:4 --no-rearm --hours 1 --dir measurements/fault-rearm-off
```

**Clock skew:** measured is the arrival time of the slot reports at
the PC. Right after the reset all nodes lag the source by about 33 ms
(span 32-36 ms): their clock only starts after booting, that of the
source when RUN is released. So a third of the 100 ms START window is
already used up. The measured drift is small, though (10.5): it takes
more than 3 h to reach the limit of 75 ms.

**ModemManager** probes newly enumerated serial devices. Afterwards one
port (0011) occasionally stayed open but mute. Remedy:
`sudo systemctl disable --now ModemManager`. The program reconnects
mute ports anyway.

**Targeted edge test:** `tools/edge_test.sh [hours]` runs three phases
with `longrun.py --flash`, each builds and flashes its firmware
itself:

| Phase | Targets | Routing | Duration | Purpose |
|-------|---------|---------|----------|---------|
| 1 | 1100 + 1011 | e-cube | H | a lot of traffic on the suspect edges `0100 -> 1100` and `0011 -> 1011`, the rest quiet |
| 2 | 1100 + 1011 | balanced | H | the same targets over other edges (edge or target node?) |
| 3 | all | e-cube | 2H | little traffic on the edges, full activity around them |

Afterwards it calls `tools/analyze_edges.py`. The script takes any
long-run directories and shows per routing and target: route, requests,
events, lost requests, rate per packet. Without loss it shows the 95 %
upper bound instead.

### 8.7 Analysis scripts

Call each as `python3 tools/<script> <dir> [window_ms]`; without it the
measurement window from `common/slot.h` applies. All of them also read
the raw logs of `longrun.py` (`<dir>/raw/`) and then separate by epoch.
Shared building blocks (paths, constants from the headers, board
mapping, splitting log lines, reading logs of the German firmware) live
in `tools/cubelog.py`.

| Script                  | Test | Output |
|-------------------------|------|--------|
| `analyze_bench.py`      | single path | rates per path, loss, warning for a CPU-limited sender, `benchmark.csv` |
| `analyze_workload.py`   | workload | model from the tables, load curves, node table, error events, `workload.csv` |
| `analyze_nodetest.py`   | node test | throughput per configuration, inflow per input, disturbed slots |
| `analyze_edges.py`      | long run | error rate per target and route |
| `analyze_cycles.py`     | long run with `--cycles` | `DIR[=LABEL] ...` side by side: calibration, transport cycles per second and per word, cycles per call, interrupts per second by source, per node; error-free slots only |
| `analyze_passes.py`     | long run with `--cycles passes` | `DIR[=LABEL] ... [--all]` side by side: budget per pass (gap), cycles per pass by kind and share, per request by what the passes did (fetch, inject, waiting, interrupts), extra cost of a pass over an idle one; error-free slots only |
| `analyze_curve.py`      | long run with `--cycles passes` (`--curve`) | `DIR[=LABEL] ... [--all] [--csv FILE] [--plot FILE]`: per level carried load, work and waiting share of the transit nodes (mean, busiest), transport IRQs/s, work per request; shares of the clock in the send window |
| `check_docs.py`         | code | checks docstrings and Doxygen comments (section 1, conventions) |

Every log line is readable on its own (`key=value`); the analysis needs
no state from other lines.

---

## 9. Assumptions and limitations

### 9.1 Assumptions

| Assumption | Reason / consequence |
|------------|----------------------|
| All boards leave reset at the same time | the only synchronisation; slot boundaries are pure arithmetic |
| Clocks run in sync well enough after the reset | ~100 ppm drift was assumed; measured -2.0 to +2.5 ppm (10.5). What matters is the START window of 100 ms: after the reset the nodes already lag the source by ~33 ms, the span grows by ~4 ms per 30 min |
| The receiver samples a bit within the 4-cycle strobe (32 ns) | the router output has no per-bit acknowledgement; holds for 10 cm cables and equal `LINK_CLKDIV` |
| Lines are electrically clean | no error protection in the protocol; a lost bit shifts the framing |
| All boards carry the same test firmware | the schedule is not exchanged |
| Internal link pins (21, 22, 26) unconnected | they carry real levels |
| Nobody sends in the guard window | the rearm at the start of the slot tears no packet apart |
| A USB port belongs to one address permanently | BOOTSEL mapping via `ports.map` |

### 9.2 Limitations of the protocol

- **No error detection, no resynchronisation.** No checksum. If a bit
  is lost, the receive stage stubbornly counts off 32 bits and stays
  misframed until the next rearm. This shows up as misdeliveries and
  gaps (signature: shift by 1, 3, 5 ... bits along the route, because
  every hop consumes 2 bits).
- **No timeouts in PIO.** A hanging handshake stays hanging until the
  slot rearms; the backpressure spreads backwards through the network.
- **Fixed packet length of 32 bits**, payload at most 24 bits (with
  4 hops), compact packets on short routes correspondingly more.
- **Directed:** a node only reaches addresses that contain its bits.
  There is no way back; responses only go to the sink.
- **Static source routing**, no adaptive route choice, no bypassing of
  disturbed edges.

### 9.3 Limitations of the implementation

- **Instruction budget full:** router 32/32 (PIO1), PIO0 31/32. Any
  extension of the router first has to free space elsewhere.
- **At most 3 outputs + LOCAL per transit node** (2-bit token, 4-entry
  jump table).
- **One packet at a time per transit node.** The input stage holds the
  ring token during reception **and** forwarding; the inputs thus
  receive one after the other. Measured: ~75k packets/s per node in
  total, whether 1 or 3 inputs (with 2 inputs ~33.75k each). Only the
  injector does without external reception and reaches ~145k/s.
- **Head-of-line blocking** at the source per link in the workload.
- **Responses in order** (FIFO per node), no reordering; at most 256
  open requests per node.
- **Counter widths:** 20 bits (benchmark), 19 bits (workload), 18 bits
  (node test) -- enough per slot, but reset between slots.
- **Comparing boards by the clock is only coarse:** boards have
  different boot offsets. "Who had an error first" cannot be decided
  between boards in the millisecond range (once led to the wrong trail
  `1110`).
- **Unconnected READY at the source** (pull-down) -> the SM never
  sends, the FIFO fills up, `pio_sm_put_blocking` blocks the CPU.
- **Output over USB blocks** not the PIO, but the node's CPU; reports
  are therefore printed on core 1.

### 9.4 Limitations of the measurement setup

- 16 USB CDC devices at the same time; after the reset they need
  seconds to re-enumerate (`SLOT_EPOCH_MS` = 8 s).
- The BOOTSEL serial number is not unique (the same for several
  boards) -> mapping only by port.
- A path can only be measured if its **target** is recording.

---

## 10. Results and findings

The measurement directories named here are local (`measurements/`, not
versioned); they were recorded with the German firmware and are read by
the current analysis scripts with identical results.

### 10.1 Single-path benchmark (`measurements/20261013-142006`, 3 passes)

152/152 paths, no loss, no gap.

| Path type                   | Paths | Rate (packets/s) |
|-----------------------------|------:|----------------:|
| source -> neighbour (local) |     4 |          ~77 900 |
| source -> 2-3 hops (local)  |    36 |  74 600 - 75 200 |
| source -> sink (4 hops)     |    24 |          ~74 600 |
| transit -> transit (local)  |    48 |  74 600 - 75 200 |
| transit -> sink, 1 hop      |     4 |         ~145 200 |
| transit -> sink, 2-3 hops   |    36 |  74 500 - 74 800 |

The path rate is almost independent of the length: the bottleneck is
the receive stage of a transit node (~75k/s). Without it
(injector -> sink) the rate doubles.

Model capacities (`analyze_workload.py`): source -> transit 78k,
transit -> transit 75k, transit -> sink 145k, internal link 145k.

### 10.2 Node test (`measurements/knoten-alle-20261013-170242`)

All 14 nodes clean in all configurations, without loss and without
misdelivery. Throughput per node ~75-78k/s without injection,
~88-104k/s with injection.

### 10.3 Workload (`measurements/last-20261014-164249`, 8 passes)

200/200 slots complete, 24 974 197 transactions, 0 loss, 0 gaps,
0 misdeliveries, no overflow.

| Strategy     | Saturation (transactions/s) | Model   | Share  |
|--------------|----------------------------:|--------:|-------:|
| e-cube       |                     103 100 | 156 000 |   66 % |
| balanced     |                     138 800 | 273 000 |   51 % |

The balanced table brings +35 %. The deviation from the model is
explained by the serial input stage (9.3): under mixed load a node
carries less than the model assumes from single edges. Longest waiting
time of a due response: 119 us.

### 10.4 Debugging the workload (2026-10-13/14)

**Symptom:** misdeliveries and gaps in ~86-101 of 200 slots, focused
around `1000`/`1110`.

**Cause:** bit loss on **source link D3** (source GP14-17 <-> `1000`
GP14-17), probably a wrong READY acknowledgement at the source ->
silent loss of one bit.

**Evidence:**
- Bit shift signatures: every stray word was a request to `1000`,
  shifted by 1 bit at `1000`, 3 at `1100`, 4 at `1010`/`1001`, 5 at
  `1110`/`1101`, 6 at `1011` -- exactly the series a lost bit on the
  edge source -> `1000` produces.
- Every run with `1000` as a target was disturbed, every run without it
  clean.
- A run in which `1000` only forwards: ~782k misdeliveries at `1000`,
  although there was nothing to deliver locally there.
- Rotation test (`CUBE_WL_ROT=3`): the load on D3 rose from 1 to 7 of
  the 14 targets, the identical edge D0 -> `0001` carried less. The
  bit loss still stayed only at `1000`. So it did not move with the
  traffic pattern but was tied to the edge.
- Grading by simultaneously active source links: D3 alone, with one or
  with two more links clean. Errors only appeared with all four links
  (few, from 140k/s), many with traffic in the upper half (25-127 of
  200).
- The node test of `1000` (gapless stream, one link) was clean.
- An early suspicion of `1110` ("fails first") was an artefact of the
  boot offsets.

**Remedy:**
- `1000` replaced -> still 144/200 disturbed.
- D3 cable **and** source Pico replaced -> 0/200.

Both were replaced at the same time and can no longer be told apart.
Probably it was the old source: it had already had a sporadic deadlock
on link `0000 -> 0001` earlier.

**Rejected explanations:**
- Hub topology -- the ports were unchanged.
- Debouncing -- the drivers are strong enough for 10 cm cables.
- Static pin fault -- the single-path and node tests had served every
  pin under full load without error. The error only appeared with
  simultaneous activity in the rest of the cube.

### 10.5 Long-run test (`measurements/langzeit-20261014-182405`)

Run time 15 h 20 min from 14 to 15 Oct 2026. Workload with all load
levels and both routings, reset every 30 min.

| | |
|---|---:|
| slots | 27 452, of which 11 faulty (99.960 % error-free) |
| transactions | 3 495 840 898 answered correctly |
| packets | 6 991 681 810 sent, 14 corrupted (all requests), packet error rate 2.0e-9 |
| data over the board links | 55.93 GB (per transaction 4 hops x 4 bytes), of which 56 bytes corrupted |
| payload (24 bits per packet) | 20.98 GB, of which 42 bytes corrupted |
| self-healing | 11 of 11 -- every faulty slot was an isolated case, no reset needed |
| resets | 28 scheduled, 1 start, 1 because of a USB disconnect of 0111 |
| throughput median | e-cube 102 800/s, balanced 138 000/s (stable over the night) |
| longest waiting time | 199 us |

**All 11 errors** occurred with **e-cube from 100k/s**, i.e. in
saturation. There were none in balanced routing, nor with e-cube below
100k/s.

| Events | Edge (last hop, dimension D3) | Finding |
|---:|---|---|
| 10 | `0100 -> 1100` | 1-2 requests to 1100 missing (13 in total); stray packets at 1100, 1101, 1110 and at the sink are requests to 1100 shifted by bits |
| 1 | `0011 -> 1011` | one request to 1011 missing |

Both edges are router outputs (fixed 4-cycle strobe without per-bit
acknowledgement) into the D3 input. In balanced routing exactly these
edges carry no requests, which explains the absence of errors there. A
request that slips before the router of 1100 ends up at 1100 itself or
at its successors -- exactly as observed. Nothing happened on 0100
itself (requests to 0100) or on its other outputs.

Error rate on `0100 -> 1100`: 10 events in 113 million packets
(3.6e9 bits), i.e. ~2.8e-9 per bit. On `0011 -> 1011`: 1 event in
113 million packets. Averaged over all links (4.5e11 bits): ~2.5e-11.
The "lost responses" (2) are none: they are corrupted requests that
were counted as responses at the sink.

The framing recovers within the slot: SELECT and READY per packet limit
a bit slip to 1-2 packets. The rearm at the start of the slot was not
needed.

**Clock drift:** measured drift of all boards between -2.0 and
+2.5 ppm, far below the assumed 100 ppm. The skew span grows by ~4 ms
per 30 min (start ~35 ms, peaks up to 46.8 ms). That is enough for
more than 3 h until the limit of 75 ms; epochs of 1-2 h would be
uncritical.

**USB:** 0011 had to be reconnected once after every reset
(ModemManager was still active), 0111 disconnected once at 05:36. The
program caught both without losing measurements.

### 10.6 Comparison PIO against SPI, 8 h each (`measurements/cmp-pio-8h`, `measurements/cmp-spi-8h`)

12-13 Nov 2026, back to back on the same cube and cables (all boards on
one hub), same configuration: workload, targets 0x7FFE, both routings,
all load levels, rearm every slot, epochs of 30 min. PIO with firmware
`0c76871`; SPI with `74025db-dirty`, whose PIO programs are those of
`9639433` (glitch immunity, 4).

| | PIO (routing in PIO) | SPI (forwarding by the CPU) |
|---|---:|---:|
| slots analyzed | 14 262 | 14 254 |
| faulty | 6 (99.958 % error-free) | **0** (100.000 %) |
| transactions | 1 821 081 606 | 3 014 634 214 |
| requests / responses lost | 8 / 8 | 0 / 0 |
| saturation balanced (median) | 138 000/s | not reached up to 250 000/s |
| saturation e-cube (median) | 102 800/s | not reached up to 250 000/s |
| level `max` balanced / e-cube | 138 400 / 102 900/s | **583 400 / 449 400/s** |
| longest waiting time of a response | 229 us | 364 us |
| longest queue of a node | 9 | 21 |
| largest backlog of the source | 890 ms (overload) | 74 us |
| resets besides start and schedule | 1 after faulty slots, 2 USB (0101) | 2 node does not report (0011) |

**SPI is faster by a factor of 4.2 (balanced) and 4.4 (e-cube) at
`max`,** contrary to the expectation that forwarding in software
costs throughput. The reason is on the PIO side, not on the SPI side:
the PIO transport is limited by its 4-phase handshake per bit (3.2) and
by the input stage of a transit node, which holds the ring token during
reception and forwarding, so its inputs receive one after the other
(~75k packets/s per node, 10.1, 11). SPI has neither: 32 bits without
acknowledgement at 7.8 MHz (~240k packets/s per link), one receiver SM
per input, and the CPU only touches one word per packet. At `max` the
source never built up a backlog, so the 583k/449k are not a saturation
of the network; which component limits there (source loop, sink,
transit CPU) is still open. The price of SPI shows in the queues: the
modes share core 0 with forwarding, open requests wait longer (364 us
against 229 us) and queues grow to 21 instead of 9.

**Errors.** SPI: none in 6.03e9 packets (upper bound at 95 %
confidence: 5e-10 per packet). PIO: 6 faulty slots, the same picture as
in 10.5 -- isolated, self-healing (4 of 6), twice the known edge into
1011 (e-cube, one request lost), twice a response missing at the sink
(balanced 200k and 250k), and one pair at 22:23 (balanced 160k with 5
requests and 5 responses lost, then three missed slot starts at 1001)
that triggered the only error reset. Unlike 10.5, two of the errors
were in balanced routing.

**First SPI attempt.** Without the glitch immunity (`measurements/spi-try1-7m8`,
7 min, firmware `74025db`), 11 of 70 slots were faulty at every load
level from 60k/s: intact requests at the wrong node, words with
corrupted upper bits, a master blocked for 1.35 s. With the three
changes in the PIO programs (4, SPI transport) not a single error
followed in 8 h -- strong evidence that SCK ringing/crosstalk on the
cables, not the protocol, was the cause.

**USB:** with SPI, 0011 did not report after the start reset and after
the first scheduled reset and cost one extra reset each; 0001 and 0010 are reconnected
after every reset in both runs (as in 10.5 with 0011).

### 10.7 CPU load of core 0, PIO against SPI (`measurements/cpuload-pio-test`, `measurements/cpuload-spi-test`)

13 Nov 2026, 10 min each (~12 slots per level), CPU load meter
(`CUBE_CPULOAD`, 7.3), otherwise as 10.6. Both 100 % error-free.
Median per level; transit = mean over the 14 nodes (busiest node in
brackets).

| Level | PIO transit | SPI transit | PIO sink | SPI sink |
|---|---:|---:|---:|---:|
| balanced 20k | 1.1 % | 0.9 % | 1.4 % | 1.4 % |
| balanced 100k | 4.9 % | 4.4 % | 7.2 % | 7.2 % |
| balanced 140k (PIO saturated) | 6.5 % (6.8) | 6.0 % (6.4) | 10.0 % | 10.1 % |
| e-cube 100k (PIO saturated) | 4.9 % (5.1) | 4.4 % (5.4) | 7.2 % | 7.2 % |
| balanced 250k | -- | 10.1 % (10.9) | -- | 18.1 % |
| balanced max (SPI 556k/s) | -- | 20.3 % (22.5) | -- | 40.7 % |
| e-cube max (SPI 448k/s) | -- | 17.1 % (24.1) | -- | 32.5 % |

- **At the same throughput the load is practically the same.** It
  comes from the workload itself (take a request, queue it, answer
  it), not from the transport: ~800 cycles per request at a transit
  node (6.5 % of 125 MHz at 10k requests/s per node). Forwarding in
  software costs only a few dozen cycles per word (get, token, put) --
  below the scatter. SPI is even a little lower: the PIO transport
  hands the words over bit-reversed, and `reverse32` runs in software
  on the Cortex-M0+ (no RBIT). Since 10.11 the router reverses in PIO.
- **Above the PIO limit the SPI load grows linearly** and no CPU is
  saturated even at `max`. At e-cube `max` the source found its link
  FIFO full in 317 674 passes per slot: the network brakes there. At
  balanced `max` (only 50 654) the source loop is close to its limit
  -- and there the meter itself costs throughput: 556k/s instead of
  583k/s without it (10.6). PIO (138.4k/102.8k) and SPI e-cube are
  unchanged.
- **Interrupts at idle: below 0.01 %** on every board (resolution of
  the noirq window). Without traffic the USB stack generates practically
  no interrupts.
- **Source:** 32-61 % with the known offset of ~31 % (7.3); only the
  increase from level to level counts (~2.5 % per 20k requests/s,
  ~150 cycles per request).

### 10.8 Forwarding by interrupt against polling (`measurements/cpuload-spiirq-test`)

13 Nov 2026, 10 min, `CUBE_NET=spi-irq` with the CPU load meter,
otherwise as 10.7. 292/292 slots error-free, the first run of the
variant. Throughput as with polling: `max` 556k/s balanced, 453k/s
e-cube (polling 556k/448k).

| Level | spi (polling) transit | spi-irq transit | sink (both) |
|---|---:|---:|---:|
| balanced 20k | 0.9 % | 1.6 % (2.0) | 1.4 % |
| balanced 140k | 6.0 % (6.4) | 10.6 % (13.0) | 10.1 % |
| balanced 250k | 10.1 % (10.9) | 17.8 % (21.9) | 18.1 % |
| balanced max | 20.3 % (22.5) | 35.5 % (44.1) | 40.7 % |
| e-cube 140k | 6.0 % (7.4) | 10.5 % (18.5) | 10.1 % |
| e-cube max | 17.1 % (24.1) | 31.3 % (**70.7**, 0111) | 32.9 % |

- **Interrupts cost ~1.75 times the load of polling** at every level;
  at the busiest node (0111, three inputs, e-cube) up to three times.
  Rough estimate at balanced 140k: ~20k forwarded and ~10k local words
  per node and second, 4.6 % more load = 5.75 M cycles/s, i.e.
  **~190 cycles more per word** -- exception entry and exit plus the
  handler's walk over the inputs, against a few dozen cycles for a
  word found by polling.
- **The comparison is relative to each variant's idle loop.** Polling
  scans the receivers in every pass, also when nothing comes: an idle
  pass at 0111 takes 2.57 us with polling and 1.30 us with interrupts
  (389k against 772k passes/s in the quiet window). That constant
  cost is in p and does not appear as load. Which variant leaves more
  to an application thus depends on what the application does with a
  pass; the hashing workload (12.2) measures that with fixed units of
  work.
- **Latency under overload:** at e-cube `max` a response waited up to
  4.1 ms (queue up to 114) against 318 us (17) with polling. The
  handlers preempt the mode's loop at the busiest nodes, which then
  fall behind with their answers. Below `max` the waiting times are the
  same (20-83 us).

### 10.9 Cycle accounting: PIO, polling and interrupts 1:1 (`measurements/cycles-pio`, `measurements/cycles-spi`, `measurements/cycles-spiirq`)

19 Nov 2026, 24 min each (~29 slots per level), cycle accounting
(`CUBE_CYCLES`, 7.3), no CPU load meter, otherwise as 10.6. 707, 710
and 707 slots, all error-free. Throughput unchanged by the
accounting: PIO 138.4k/102.8k, `spi` 583.5k/448.3k, `spi-irq`
583.5k/456.3k (balanced/e-cube `max`). Tables:
`python3 tools/analyze_cycles.py measurements/cycles-pio=pio
measurements/cycles-spi=spi measurements/cycles-spiirq=spi-irq`.

Calibration on every board alike: an empty interrupt costs core 0
**27 cycles** (entry + return + exit, thread in flash or in RAM), an
empty timed call 11, the shim 107 more per interrupt (taken out).

**Cycles of core 0 per event** (transit, median over the slots, mean
over the nodes; offsets of the measurement taken out):

| Event | PIO | spi (polling) | spi-irq |
|---|---:|---:|---:|
| forward a word | **0** (router in PIO) | in the scan, see below | **1 interrupt, 230 / 270 / 293** at 1 / 2 / 3 inputs |
| fetch a local word | 53 (FIFO + `reverse32`) | in the scan | interrupt as above + 93 from the ring |
| inject a response | 13 | 49 | 61 |
| `net_receive()` without a word (every pass) | **19** | **177 / 209 / 240** at 1 / 2 / 3 inputs | **79** |
| transport work per word handled | 68 | 166 | 330 |
| interrupts per word | 0 | 0 | **1.00-1.07** (`max`: up to 1.38 at 0111) |

**Per second, transit mean (busiest node in brackets).** Work = fetch,
inject, transport interrupts with entry and exit, and what an empty
call costs beyond its idle cost (polling forwards there); share = of
the clock in the send window:

| Level | PIO work | spi work | spi-irq work | spi-irq transport IRQs/s |
|---|---:|---:|---:|---:|
| balanced 20k | 0.08 % | 0.45 % | 1.18 % | 4 289 |
| balanced 140k | 0.53 % (0.56) | 3.34 % (4.02) | 7.49 % (10.20) | 29 595 (38 743 at 1110) |
| balanced 250k | PIO saturated | 5.97 % (7.18) | 13.15 % (17.75) | 52 079 |
| balanced `max` | 0.54 % at 138k | 13.85 % (16.71) | 29.66 % (38.76) | 116 903 (143 287) |
| e-cube 140k | 0.40 % at 103k | 3.35 % (5.27) | 7.45 % (16.73) | 29 425 (65 515 at 0111) |
| e-cube `max` | 0.40 % at 103k | 10.86 % (18.30) | 24.29 % (58.26) | 100 384 (271 154 at 0111) |

All other interrupts of core 0 are the same in all three transports and
independent of the load: **~25 per second** (USBCTRL ~11, the stdio
background task on user IRQ 31 ~12, TIMER_3 ~2), together ~20k cycles/s
= 0.016 % of the clock. With PIO and with polling these are the only
interruptions; with `spi-irq` the transport adds ~one per word.

- **Forwarding costs PIO nothing, polling ~150 and an interrupt ~260
  cycles per word.** The interrupt handler costs ~190 cycles plus ~35
  per input it walks; it almost never finds more than one word (1.00
  words per interrupt below `max`), so there is no batching to amortise
  the entry. That matches the estimate of 10.8 (~190 more per word than
  polling): measured 330 against 166.
- **Closing the cycle budget of a slot** (250 M cycles = timed calls +
  interrupts + L per pass + m per request, least squares over all
  slots): L = 95 / 92 / 91 cycles per pass for PIO / spi / spi-irq --
  the same loop code, as it should be -- and m, the mode's work per
  request outside the transport, **344 for spi, 346 for spi-irq, but
  ~805 for PIO** (residual 3 % of the slot for PIO, 0.3-0.7 % for the
  SPI variants). PIO thus seemed to cost ~460 cycles per request that
  do not appear in any timed call. **Not the XIP cache:** a 10 min run
  with its counters (`measurements/cycles-xip-pio`, `xip_acc`/`xip_hit`)
  gives ~550 misses per slot at every level, against ~14 700 requests
  per slot at balanced 140k. **Resolved in 10.10: an artefact of this
  model.** Passes are not alike (one with a response waiting costs
  12-16 cycles more), and with `spi-irq` the number of passes falls
  with the load, so L and m cannot be separated; timed pass by pass, PIO
  costs per request what the SPI variants cost.
- **Per request in total** (transport + m) the budget gives PIO ~870,
  polling ~760 and interrupts ~1280 cycles -- matching the meter of
  10.7/10.8 at balanced 140k (6.5 / 6.0 / 10.6 % at 10k requests/s per
  node = 810 / 750 / 1330 cycles). So the meter was right about the
  totals; the split between transport and mode is what the accounting
  adds. The split by this model is superseded by 10.10.
- **The 75 cycles of 10.8 are found:** an empty `net_receive()` costs
  79 cycles with `spi-irq` against 19 with PIO. It was a real function
  in RAM (called from the mode in flash) that saved eight registers
  because of its rarely used path for the held local words; PIO's is
  inline. Since then inline as well, see below.
- **Polling pays in every pass:** 177-240 cycles per empty call, ~145
  plus ~32 per input -- at 0111 about 1.9 us of every pass, whether a
  word comes or not. It is only "free" as long as the main loop has
  nothing else to do.
- **Busiest node:** 0111 at e-cube `max` spends 58 % of its clock on
  the transport with interrupts (271k interrupts/s, 1.38 words each),
  18 % with polling, 0.4 % with PIO.
- **PIO's CPU share does not grow with the load beyond its own limit**
  (138k/103k): the CPU only fetches its own requests and injects the
  responses, 68 cycles per request in the transport calls.

**`spi-irq` with an inline `net_receive()`**
(`measurements/cycles-spiirq-inline`, 19 Nov 2026, 24 min as above,
708 slots, all error-free). The ring state moved into the header,
`net_receive()` is `static inline` there; only moving held local words
into the ring stays a function (`net_ring_refill()`, only called when
the ring was full). Against `measurements/cycles-spiirq`:

| | before | inline |
|---|---:|---:|
| `net_receive()` without a word (every pass) | 79.3 | **23.7** (PIO: 19) |
| `net_receive()` with a word | 92.6 | **30.7** (PIO: 53) |
| transport interrupt incl. entry/exit (balanced 140k) | 262.4 | 254.1 |
| transport work per word (balanced 140k) | 331 | **302** |
| work share balanced 140k (busiest node) | 7.49 % (10.20) | **6.92 %** (9.65) |
| work share balanced `max` (busiest node) | 29.66 % (38.76) | **27.06 %** (36.38) |
| work share e-cube `max`, 0111 | 58.26 % | 57.72 % |
| throughput balanced / e-cube `max` | 583.5k / 456.3k | 583.5k / 456.3k |

- Every pass of the main loop saves ~55 cycles; that is idle time and
  so not in the work share, but it shortens the loop.
- The handlers got 8 cycles cheaper as well (the ring's fields now
  share one base address).
- Per word the interrupt remains: ~250 cycles against ~150 for polling
  and 0 for PIO. Interrupts per word unchanged (1.00-1.07), and so is
  the throughput -- the network limits it, not core 0.

### 10.10 Pass timing: where a request's cycles go (`measurements/passes-pio`, `measurements/passes-spi`, `measurements/passes-spi-irq`)

19 Nov 2026, 24 min each, `longrun.py --cycles passes` (7.3, pass
timing), otherwise as 10.9 (`spi-irq` with the inline `net_receive()`).
708, 707 and 708 slots, all error-free. Tables:
`python3 tools/analyze_passes.py measurements/passes-pio=pio
measurements/passes-spi=spi measurements/passes-spi-irq=spi-irq`.

**The budget closes.** Per pass 41.7-43.3 cycles are in no timed pass
and no interrupt (jump back, half of the measurement), the same at
every level and for all three transports. Nothing of the slot is
missing any more.

**Cost of a pass** (transit, mean over the nodes, offsets and interrupts
taken out):

| Pass | PIO | spi | spi-irq |
|---|---:|---:|---:|
| idle (no word, queue empty) | **78** | 285 | 98 |
| + a response waits, not due yet (due check) | +12 | +16 | +16 |
| + one word fetched (request taken into the queue) | +214 | +398 | +171 |
| + one response injected | +90 | +126 | +131 |
| passes per second (balanced 140k) | 907k | 353k | 743k |

**Per request at balanced 140k** (~7 500 requests/s per node; cycles
beyond idle passes, median over the slots):

| | PIO | spi | spi-irq |
|---|---:|---:|---:|
| fetch (passes with words) | 215 | 403 | 175 |
| inject | 88 | 123 | 126 |
| waiting for the due time | 385 | 190 | 384 |
| interrupts (true cost, without the shim) | 4 | 4 | **753** |
| total | 693 | 720 | 1 439 |

- **PIO costs per request what the SPI variants cost.** Without
  interrupts: PIO 694, polling 720, `spi-irq` 686. The ~460 cycles of
  10.9 do not exist; they came from the budget model with one cost per
  pass. The same model fitted to these runs gives m = 725 / 754 / 451
  again, although the passes show 694 / 720 / 686: with `spi-irq` the
  passes per second fall with the load (817k at 20k, 532k at `max`), so
  the cost per pass and per request are not separable.
- **The largest share is waiting, and that is the workload, not the
  transport.** A response is due 0-100 us after its request
  (`WL_DELAY_MAX_US`, 7.3); until then every pass checks the due time
  of the head of the queue and finds it is not yet reached, 12-16
  cycles more than an idle pass. That costs per request the passes in
  the waiting time (~35-40 us) times 12-16 cycles: the faster the loop,
  the more of it -- PIO and `spi-irq` ~385, polling with its slow pass
  190. In a real node these would be idle cycles; the share falls with
  the load (balanced 20k: 478, `max`: 118 for the SPI variants), because
  waiting times of several requests overlap.
- **The work proper per request:** fetch + inject = **303** for PIO,
  301 for `spi-irq`, 526 for polling. A fetched word costs PIO ~40
  cycles more than `spi-irq` (`reverse32()` and the FIFO read against
  the ring; since 10.11 only ~10), an injected response ~40 cycles
  less.
- **`spi-irq` pays ~750 cycles per request in interrupts**: ~3
  interrupts per request at this node, ~250 cycles each (entry, handler,
  exit). PIO and polling see only the ~25 other interrupts per second
  (10.9). The steal of the accounting is higher (~360 per interrupt):
  it contains the shim's own ~107 cycles (`rts - rt`), which the
  firmware without accounting does not have; `analyze_passes.py`
  counts interrupts at their true cost and uses the steal only for the
  gap. (Up to 2026-11-20 it used the steal here, and this table showed
  1 070 / 1 756.)
- **Rare kinds:** "due, but injector full" occurs below `max` almost
  never (< 0.01 % of the passes); at `max` with polling 0.03-0.21 such
  passes per request. With one or two passes of a kind in a slot the
  sum can come out a few cycles below zero (interrupt taken out by what
  the shim measured); `analyze_passes.py` reads the sums as signed.

### 10.11 PIO router: bit reversal in PIO instead of on the CPU (`measurements/cycles-pio-noreverse`, `measurements/passes-pio-noreverse`)

The router used to shift its ISR left, so that `mov pins, isr` put the
newest bit on OUT_DATA and the token landed in the low bits for `out
pc, 2`; a local packet then reached the CPU bit-reversed, and
`net_receive()` reversed it in software (`reverse32()`, ~35 cycles on
the M0+ without RBIT). Now the ISR shifts right and the program reads
it reversed with the MOV operator `::`: `mov pins, ::isr` (bit 0 of the
reversed ISR = newest bit) and `mov osr, ::isr` before `out pc, 2` (the
same two token bits as before, so packets and `reverse_token()` stay
as they are). After 32 bits the first bit received is at bit 0, the
word goes to the CPU in reading order. Same instruction count (32 of
32), same timing; `reverse32()` is gone.

19 Nov 2026, 24 min each, PIO, as 10.9 (`--cycles`) and 10.10
(`--cycles passes`). 710 and 707 slots, all error-free; throughput
unchanged (138.4k / 102.8k at balanced / e-cube `max`).

| Transit, mean over the nodes | before | after | `spi-irq` |
|---|---:|---:|---:|
| `net_receive()` with a word | 53.1 | **18.5** | 30.7 |
| `net_receive()` without a word | 18.9 | 16.1 | 23.7 |
| `net_inject()` | 13.4 | 12.1 | 60.7 |
| transport work per local word (balanced 140k) | 67.8 | **33.0** | 302 per word handled |
| pass with one word fetched, over idle | +214 | **+185** | +171 |
| fetch per request (balanced 140k) | 215 | **186** | 175 |
| inject per request | 88 | 91 | 126 |
| waiting per request (due check) | 385 | 451 | 384 |

- **Fetching a local word now costs PIO less than `spi-irq`** in the
  call (18.5 against 30.7); per request the passes with words are
  within ~10 cycles of each other (186 against 175).
- **The due check got 2 cycles dearer** (+14 instead of +12 per waiting
  pass), from a different register allocation of the same C code. At
  ~920k passes/s, a quarter of them waiting, that is +66 cycles per
  request -- idle time again, which shows how much the "waiting" figure
  of 10.10 depends on the loop and how little on the work.
- At low load the work per second from the call accounting is dominated
  by a 0.1-cycle difference between the mean empty call and the idle
  reference times ~950k passes/s; the per-call figures are the reliable
  ones there.

### 10.12 Single-path benchmark with SPI, and what limits `max` (`measurements/bench-pio`, `measurements/bench-spi`, `measurements/bench-spi-irq`)

19 Nov 2026, one pass each (152 paths x 2 s), firmware without options
except `--net`. All 152 paths without loss, gap or foreign traffic in
all three transports.

| Path type | PIO | spi | spi-irq |
|---|---:|---:|---:|
| source -> neighbour | 77 925 | 234 274 | 234 273 |
| source -> 2-4 hops | 74 528 - 74 697 | 233 879 - 234 281 | 233 878 - 234 273 |
| transit -> transit | 74 627 - 75 217 | 233 871 - 234 722 | 233 877 - 234 721 |
| transit -> sink, 1 hop | 145 219 | 234 082 | 234 083 |
| median over all paths | 74 644 | 234 031 | 234 032 |
| send FIFO full in the passes of the sender: source / transit | 0.95 / 0.93 | 0.82 / 0.35 | 0.82 / 0.56 |

- **PIO unchanged** against 10.1 (also after 10.11): the input stage
  of a transit node (~75k/s) limits every path through it, the
  injector -> sink alone reaches 145k.
- **SPI: 234k packets/s on every path**, whatever its length and
  whether the transit nodes forward by polling or by interrupt
  (spread 0.4 %). 4.27 us per packet: 4.10 us for 32 bits at 7.8 MHz
  plus ~21 cycles of framing and handshake. The link is the limit, not
  the forwarding: 3.1 times PIO.
- `analyze_bench.py` warns for 88 paths of `spi` that the sender found
  room in its FIFO in most passes: the transit's polling pass (the
  scan of the inputs alone 180-240 cycles, 10.9) is about half as long
  as a packet on the link (534 cycles), so it refills a word in nearly
  every pass. Same rate as `spi-irq`, so not a CPU limit (7.2).

**What limits the maxima of the workload.** The source sends at `max`
as fast as it can, with head-of-line blocking: a request whose first
link is busy waits, and the pass counts `full`. Its 1.5 s send window
has 187.5 M cycles. Fitting cycles = sent x S + full x F to the median
WLTX of 10.9/10.10 (balanced and e-cube `max`, each transport on its
own) gives in all three transports the same **S = 203 cycles per
request sent and F = 96 per pass with the link busy** -- the source
never idles, its cost per pass is the same C code everywhere.

| | sent / slot | full / slot | source passes blocked | busiest link | limit |
|---|---:|---:|---:|---:|---|
| `spi-irq` balanced `max` (583.5k) | 875 265 | 104 814 | 11 % | 166.7k (71 % of 234k) | **CPU of the source** |
| `spi-irq` e-cube `max` (456.3k) | 684 412 | 507 564 | 43 % | 228.1k (**97.5 %**) | **links 0000>0001 and 0111>1111** |
| PIO balanced `max` (138.4k) | 207 606 | 1 507 259 | 88 % | -- | network (input stages) |
| PIO e-cube `max` (102.8k) | 154 132 | 1 619 858 | 91 % | -- | network (input stages) |

- **Balanced SPI is limited by the source's CPU:** ~203 cycles per
  request; without any blocked pass at most 125 MHz / 203 = 616k. That
  the CPU load meter cost throughput here (583k -> 556k, 10.7) fits:
  every cycle taken from the source is a request not sent. More would
  need a cheaper source loop or a second core sending.
- **E-cube SPI is limited by two links:** e-cube sends half of all
  requests over 0000>0001 (dimension 0 first) and half of all responses
  over 0111>1111; at 456.3k both carry 228.1k, 97.5 % of the 234k of
  the single path. `spi` reaches 448.3k (224k, 96 %).
- **PIO is limited by the network**, the source finds the link busy in
  ~90 % of its passes. Quantitatively the model (`analyze_workload.py`)
  with 75k per input stage gives 273k / 156k, measured is half / two
  thirds of that; the busiest node sees 39.5k / 51.4k arrivals, below
  the 75k of a single input. The serial input stage (one token for all
  inputs, 4.1) is the candidate, not yet modelled.

### 10.13 A/B long-run test, PIO against `spi-irq` (`measurements/ab-20261121`)

21/22 Nov 2026, firmware `b47d2d1`, eight alternating blocks of 2 h
(PIO first), default plan (12 levels x 2 routings, 2 s slots), 30 min
epochs. Before the run two wiring faults were found and removed: an
unplugged RUN line (nodes missed the cube reset) and a scrap of wire
under the `0100` socket that intermittently shorted GP10 and GP13 of
edge `0000 -> 0100`. Afterwards the single-path benchmark was clean on
all 152 paths.

| | PIO | `spi-irq` |
|---|---:|---:|
| complete slots | 14 278 | 14 260 |
| faulty slots | 5 | 0 |
| requests sent | 1.82 x 10^9 | 3.02 x 10^9 |
| packets lost | 8 223 | 0 |
| balanced `max`, range of the block medians | 138 440 - 138 461 | 583 454 - 583 491 |
| e-cube `max`, range of the block medians | 102 842 - 102 868 | 456 312 - 456 368 |
| longest wait of a due response | 194 us | 5 020 us |

- **Throughput is stable:** the block medians of `max` differ by at
  most 0.03 %, so drift between the blocks plays no role.
- `spi-irq` carries 4.2 times (balanced) and 4.4 times (e-cube) the
  load of PIO. The waiting times are not like for like, since each
  transport reaches them at its own load.
- Of all resets in the A/B blocks and the curves (10.14), three were
  unplanned, all with `spi-irq` and all about 20 s after an epoch
  start, at low load: `1100` lost USB once, `0011` stopped reporting
  twice. The cause is not known.

### 10.14 Load curves of the transit nodes (`measurements/curve-pio`, `measurements/curve-spi`, `measurements/curve-spi-irq`)

22/23 Nov 2026, 8 h per transport, `--curve --cycles passes`: 194
levels (1k..150k in 1k steps, 160k..580k in 10k steps, `max`) x 2
routings, 25-41 error-free slots per level. Work is the share of the
clock in the send window, with interrupts at their true cost (10.10)
and without the waiting for due responses.

| | PIO | `spi` | `spi-irq` |
|---|---:|---:|---:|
| work per request at 100k/s, cycles | 280 | 529 | 1 061 |
| mean work per 100k/s carried | 1.57 % | 3.02 % | 5.93 % |
| busiest node per 100k/s, balanced | 1.66 % | 3.23 % | 7.77 % |
| busiest node per 100k/s, e-cube | 1.66 % | 3.33 % | 11.77 % |
| balanced `max`: responses/s | 138 470 | 584 726 | 584 712 |
| balanced `max`: work, mean / busiest | 2.20 / 2.33 % | 18.33 / 20.07 % | 33.98 / 43.32 % |
| e-cube `max`: responses/s | 102 869 | 448 925 | 456 236 |
| e-cube `max`: work, mean / busiest | 1.65 / 1.74 % | 14.21 / 18.14 % | 27.68 / 62.42 % |

- **The load is linear in the carried traffic** in all three
  transports. Polling costs about twice the CPU of PIO, interrupts
  about four times.
- **No transport is limited by the CPU of the transit nodes.** Even
  the busiest node (`0111`, e-cube, `spi-irq`) stays at 62 %. The
  limits are those of 10.12.
- **E-cube concentrates the interrupt load:** at 100k/s its busiest
  node does 2.1 times the mean work (12.54 % against 6.05 %), with
  balanced routing 1.3 times (8.08 % against 6.07 %).
- **The paced source ends at ~367k/s (balanced) and ~363k/s (e-cube)
  with SPI.** Unpaced, the same network carries 585k and 449-456k, so
  this plateau is the cost of the Poisson pacing in the source (~340
  cycles per request against ~203 unpaced, 10.12), not a network limit.
  The levels from 370k to 580k therefore all measure the same load, and
  the range between ~367k and `max` is not covered by the curve.

### 10.15 Rare faults with PIO: bit slip on `0000 -> 1000`

Over all runs of 10.13 and 10.14, **9 of 28 539 PIO slots were faulty,
against 0 of 42 753 SPI slots** (`spi` and `spi-irq`, 8.56 x 10^9
requests over the same wires). PIO lost 13 436 of 3.58 x 10^9 packets
(3.7 ppm). All 9 slots had an offered load of at least 100k/s, which
applies to 49 % of the PIO slots.

- **Three slots hold 13 430 of the lost packets.** In each, the first
  stray words at `1000`, `1100` and `1101` are requests to `1000`
  shifted by 1, 3 and 5 bits (in two of the slots also at `1110`).
  That is the series of a bit lost on the edge `0000 -> 1000`, the
  signature of 10.4. In one of the three (`curve-pio`, epoch 7) the
  responses of `0001` were disturbed as well (531 gaps at the sink).
- **The other six slots lost one packet each:** four responses at the
  sink (three from `0011`, one from `0101`), two requests to `1101`.
  They show no common edge.
- Each faulty slot healed by itself at the next slot change; no reset
  was needed.

Not settled: whether the slip comes from the PIO receiver or from the
edge. That SPI stayed clean on the same wires points to the PIO path
but does not prove it, since SPI has a different timing on the line.
The statistics treat the slots as independent (Fisher, one-sided:
p = 0.0003 for PIO against SPI), although the faults cluster in time.

---

## 11. Open points

- [ ] Find the cause of the rare PIO bit slip on `0000 -> 1000` (10.15),
      with a targeted test of this edge under load.
- [ ] Check the old source Pico (noted in `tools/boards.retired`) on a
      test bench, to tell board and cable apart as the cause.
- [ ] Decouple the input stage (hand the token on after reception
      instead of after forwarding), to raise the ~75k/s limit per node
      -- so far fails on the instruction budget of PIO0.
- [ ] Error detection in the packet (e.g. parity/marker) and
      resynchronisation of the framing without a slot change.
- [x] Removed the old edge run and the two-board prototypes
      (2026-10-15). The backup of the state before is kept outside the
      project.
- [x] Code rework, part 1 (2026-10-22): one file per mode, a hardware
      layer per firmware, a common schedule (`slot.h`) and report
      handover (`report.h`). Builds without warnings with `-Wall
      -Wextra`.
- [ ] Node test, single input with 0 % local and injection: the
      throughput jumps from slot to slot between two stable values
      (tool: ~101 400 or ~89 700 packets/s), independent of the
      firmware version (old and new firmware compared on 2026-10-22,
      likewise already in the runs of 13 Oct). Probably the order of
      injector and input stage in the token ring locks into one of two
      phases. Unexplained.
- [x] Flashing all boards: 0010 failed regularly. The cause was the
      start reset of the source flashed first (8.4). Flashing paths
      unified in `tools/firmware.py` (2026-10-22).
- [ ] Narrow down rare bit slips on router edges in D3
      (`0100 -> 1100`, `0011 -> 1011`, ~1e-9, only in saturation), see
      10.5.
- [x] Long run with periodic reset: `tools/longrun.py` (8.6).
- [x] Code, tools and documentation translated to English (2026-10-28);
      the German state is kept as the tag `german-final`, old logs stay
      readable (section 1, conventions).
- [ ] Is the rearm at every slot still needed? Since the fixes to
      READY and the invalid tokens, a bit slip stayed within 1-2 packets
      in the long run (10.5); whether a state machine can still hang
      permanently is open. Option `CUBE_REARM=OFF` / `longrun.py
      --no-rearm` (2026-11-10); to be measured against the edge test,
      phase 1 (`--targets 0x1800 --route e-cube`), with and without
      rearm. Isolated faulty slots -> the rearm is not needed;
      consecutive faulty slots -> a fault carries over, `pc_end` shows
      where. 12 h with and without rearm (2026-11-11/12): no fault at
      all, so the question stays open; therefore deliberate faults with
      `CUBE_FAULT` (section 4, 2026-11-12). Result for `extra` (+1 bit)
      on `0100 -> 1100`: every hit cost 1-2 packets in its slot, the
      following slot was error-free -- with rearm 61 of 61, without
      rearm 74 of 74 and, with the READY condition, 83 of 83. The
      framing recovers at the next packet by itself; no state machine
      hung. Open: a lost strobe (`drop`, -1 bit), where the receiver
      waits in the middle of a packet.
- [x] PIO transit nodes seemed to spend ~460 cycles per request more
      than the SPI variants (10.9, budget). Resolved by timing whole
      passes (2026-11-19, 10.10): an artefact of the budget model; per
      request PIO 694, polling 720, `spi-irq` 686 cycles without
      interrupts. The largest part is the due check while a response
      waits (workload, not transport).
- [x] spi-irq: inline fast path for `net_receive()` (2026-11-19, 10.9:
      79 -> 24 cycles per pass, 93 -> 31 per word). The handler still
      finds ~1 word per interrupt, so batching would only help near
      `max`.
- [ ] PIO workload maximum (138.4k / 102.8k) only reaches 51 / 66 % of
      the capacity model; model the token ring of the input stage with
      several active inputs (10.12).
- [ ] Compensate the start offset of the nodes (~33 ms) in the source,
      so that the START window is fully available as drift reserve
      again.

---

## 12. Planning: next benchmarks

State of planning: 2026-10-14. The goal is two kinds of benchmarks: a
**realistic workload** with real computation and a **cleanroom test**
for pure maximum throughput. Both should run on today's PIO
architecture and on alternative implementations.

### 12.1 Foundations for all plans

**Separate the transport layer** -- done on 2026-11-12, see 4
(transport layer). All tests run on top of it unchanged (single path,
workload, hashing, cleanroom). Underneath only the implementation is
swapped: PIO, PIO-SPI, CPU bit banging, UART, I2C. Slot plan, RUN
synchronisation, triple bookkeeping and analysis stay identical -- only
that makes the variants comparable, and each new one only costs the
transport layer.

Two differences from the first sketch (a single `net_send(dim, w)` /
`net_recv(&w, &in)` for everybody):

- The interface is **per role**. The source has one queue per output
  (a full link must not hold up the others), the transit node one
  injection queue, the sink one queue per input (the modes check the
  input).
- **Forwarding belongs to the transport.** A transit node's mode only
  sees packets for itself. With PIO the router forwards; with an
  implementation in which the CPU forwards, that loop is part of the
  transport, not of the mode.

**Versioning.** Git has been set up since 2026-10-22 (without
measurement data and device-specific files, see `.gitignore`). Every
firmware writes commit and test mode options as a `VERSION` line into
its log (7.1), so that every measurement can be assigned to a state of
the code.

**Clock alignment over a SYNC line.** End-to-end latency cannot be
measured so far, because the boot offsets are in the millisecond range
(see 9.3). Remedy: an additional line from the source to all nodes.
Each one time-stamps the edge by interrupt and then knows its offset to
about 1 us. Candidates are GP0/GP1, because the UART output is not used
(`CUBE_LOG_UART=OFF`). This makes latency percentiles (p50/p99/p99.9)
possible.

### 12.2 Realistic workload: integer hashing

The random processing time is replaced by real computation.

- **Hash function:** Murmur3 or xxHash32. The RP2040 multiplies 32 bits
  in one cycle, both are cheap there. SHA-256 would be very expensive
  on the M0+ -- at most as a load level of its own.
- **Controllable work:** the request carries a key and an iteration
  count k, the node hashes k times. The distribution of k is the
  workload:
  - constant
  - bimodal
  - Pareto (heavy tail: a few very long jobs)
  - proof of work (searching a nonce): gives a geometrically
    distributed processing time by itself
- **The payload is not enough:** next to address and number 24 bits
  remain. Ways out:
  - shorten the hash to 8-12 bits
  - shrink the number
  - multi-part messages. That works because deterministic routing
    preserves the order per stream; the sink reassembles per sender.
- **Checking:** if the sink recomputes every hash, it carries the whole
  computing load and becomes the bottleneck. So check by sampling
  (e.g. every 64th response) or offline.
- **Who computes:** if core 0 blocks while computing, the router's RX
  FIFO fills up and the backpressure goes into the network. That is
  realistic but has to be a deliberate decision. Alternative: compute
  on core 1.
- **Code in RAM:** hash and transport code with `__not_in_flash_func`,
  otherwise XIP cache misses distort the timings.

**Comparison with a single board -- minimum granularity.** A Pico with
two cores manages 2/t jobs per second if a job takes t. The cube
manages at most min(139k/s, 14/t).

| Work per job t      | single board | cube           | winner                |
|---------------------|--------------|----------------|-----------------------|
| < ~14 us            | 2/t          | network-bound  | single board          |
| ~14-100 us          | 2/t          | 139k/s         | cube, growing         |
| >> 100 us           | 2/t          | 14/t           | cube, factor -> 7     |

From about 1800 cycles per job the cube pays off. To be measured:
speedup over t, and strong scaling with 2, 4, 8, 14 worker nodes. The
source must be able to generate the requests fast enough.

### 12.3 Cleanroom: maximum throughput

- **Definition according to RFC 2544:** highest rate without loss, by
  binary search instead of fixed load levels.
- **Take the CPU out:** packets by DMA from a precomputed buffer into
  the TX FIFOs, at the sink by DMA into a ring buffer. So the network is
  measured, not the CPU.
- **Traffic patterns** after Dally & Towles:
  - uniform
  - hotspot
  - permutations
  - neighbours

  Adapt them to the directed cube, because only targets whose address
  contains the own bits are reachable.
- **Curves per pattern:** offered versus carried load, latency versus
  load.
- **Show bottlenecks separately:** link capacity, node capacity,
  bisection bandwidth.
- **Expectation:** a transit node needs ~25 cycles per bit for
  reception and ~25 for forwarding over the internal link, one after
  the other. That gives the ~75k/s. A hardware UART (~7.8 MBaud) would
  arithmetically reach ~190k packets/s per link, an SPI slave
  (~10 MHz) more still.

  PIO probably does not win here; its strengths lie elsewhere:
  - routing entirely without CPU
  - free choice of pins
  - any number of links

  Known levers for the PIO variant:
  - decouple reception and forwarding (double buffering)
  - two-phase instead of four-phase handshake (every edge counts,
    halves the round trips)
  - several data lines per link

### 12.4 Comparison: CPU implementation without PIO

- One interrupt per bit has no chance: the entry alone costs 50-100
  cycles with SDK overhead. Realistic is a core 1 polling the pins in a
  loop, and core 0 for the application.
- **Trap: the router output only strobes for 4 cycles (32 ns) without
  per-bit acknowledgement.** No polling loop samples that reliably. A
  mixed network (CPU node receives from a PIO router) therefore does
  not work without further ado. Either the CPU variant gets the
  interlocked handshake on all links, or the comparison runs at a
  larger `LINK_CLKDIV`.
- Evaluation framework: the **LogP model**.
  - L: latency
  - o: CPU overhead per message
  - g: minimum gap between messages
  - P: number of processors

  PIO lowers above all o -- exactly this difference the comparison
  should show.

### 12.5 Rebuild on UART, SPI and I2C

Two hardware instances per interface each, more through PIO.

- **UART fits best.** Our edges are directed, so one UART instance
  serves an input (RX) and an output (TX) at the same time. Every node
  has exactly four edges. Two hardware UARTs thus cover 2 inputs +
  2 outputs; nodes with 3 inputs or 3 outputs need a PIO UART. RTS/CTS
  corresponds to READY. Bonus: UART resynchronises per byte, a lost bit
  does not destroy the framing permanently.
- **SPI:** a master with several CS lines is practically our transit
  output (shared DATA/STROBE plus SELECT). Several inputs to one slave
  do not work, though, because several masters on one bus collide --
  every input needs its own slave instance. Peculiarities of the
  RP2040 slave:
  - clock at most about clk_peri/12
  - with CPHA=0, CS has to toggle per frame

  **Decision (2026-11-12): SPI in PIO on the existing wiring** as the
  reference. Every edge already has the SPI lines: DATA = MOSI,
  STROBE = SCK, SELECT = CS; READY stays as flow control ("slave has
  room"), an extension beyond SPI. A transit node is one master
  (shared DATA/STROBE, a CS per output), every input its own slave SM.
  The CPU forwards: it reads the token from the slave's FIFO, consumes
  it and hands the word to the master. The reference thus compares
  **routing in PIO against a standard protocol with forwarding in
  software** -- with the same wires, pins and synchroniser. That is the
  overhead o of the LogP model (12.4). The SPI clock is a free
  parameter of its own.

  Hardware SPI does not fit the wiring: the SPI functions sit on GPIO
  n mod 4 = 0 RX, 1 CSn, 2 SCK, 3 TX, in aligned groups of four per
  instance (0-7, 16-23 SPI0; 8-15, 24-29 SPI1). Our blocks have DATA on
  2 mod 4, STROBE on 3, SELECT on 0, and the transit output DATA on
  GP28 (RX function). Even with lines reinterpreted and directions
  turned round, only the inputs D0 (SPI0) and D2 (SPI1) would fit, and
  there are only two instances for up to three inputs and three
  outputs. Hardware SPI therefore stays with the rebuild below.
- **I2C** is a counter-design: a bus with addressing and arbitration
  instead of point to point, at most 1 MHz, flow control by clock
  stretching. Good for the comparison "bus versus point to point",
  orders of magnitude below in throughput.
- **Wiring trap:** the hardware functions sit on fixed pins, input and
  output of the same function on different ones (e.g. UART0 TX on
  GP0/12/16/28, RX on GP1/13/17/29). The source and input blocks are
  wired pin to same pin today (GP14 <-> GP14), which does not fit.
  Plan an assignment first that covers as many variants as possible
  with the same cables, instead of replugging for each.

### 12.6 Further measurements

- **Bit error rate test (BERT) per link** with PRBS patterns
  (PRBS7/PRBS31). Zero errors in N bits means by the rule of three
  BER < 3/N at 95 % confidence -- "ran clean" becomes a solid number.
  The experience with source link D3 (10.4) shows how necessary that
  is.
- **Explore the margin:** shift the system clock, strobe width or
  `LINK_CLKDIV` until errors appear. Then it is known how far the
  operating point is from the limit.
- **Energy per transaction:** INA219 per board or current measurement
  in the supply. A second axis of comparison for PIO, CPU and hardware
  interfaces.

### 12.7 Measurement methodology

- An open load generator (Poisson, as now) and a closed one (N open
  requests) are different experiments -- always state which one ran.
- Measure latency from the **scheduled** send time, otherwise
  coordinated omission distorts the result. `backlog_us` is already the
  starting point for that.
- Several passes, results with a confidence interval.
- Percentiles instead of means for latency.

### 12.8 Literature and existing methodology

| Source | What for |
|--------|----------|
| Dally & Towles, *Principles and Practices of Interconnection Networks* | performance evaluation of interconnection networks: traffic patterns, warm-up and drain, load curves |
| RFC 2544 / RFC 2889 | benchmark methodology for network devices: throughput without loss, back-to-back bursts, head-of-line blocking (2889) |
| OSU Micro-Benchmarks (MPI) | ping-pong latency, bandwidth, message rate, all-to-all |
| Culler et al., LogP / LogGP | evaluate overhead, gap and latency separately |
| Amdahl / Gustafson | comparison with the single board, scaling |
| Dean & Barroso, *The Tail at Scale* | why p99 matters more than the mean |

### 12.9 Order

1. [x] Separate the transport layer (12.1, 2026-11-12)
2. [x] Set up git, commit hash and build options in the logs
       (2026-10-22, `VERSION` line)
3. [x] PIO-SPI as the second transport, on the existing wiring (12.5,
       2026-11-12; 4, SPI transport)
   Result of the first comparison: 10.6; CPU load 10.7, cycle
   accounting 10.9, forwarding by
   interrupt (`spi-irq`) 10.8.
4. [ ] SYNC line and clock alignment (12.1)
5. [ ] Hashing workload and single-board comparison (12.2) -- without
       hardware changes
6. [ ] Cleanroom with DMA on PIO (12.3)
7. [ ] CPU implementation (12.4)
8. [ ] UART, hardware SPI, I2C (12.5) -- last, because only they need
       new wiring
