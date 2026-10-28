#ifndef LINK_CONFIG_H
#define LINK_CONFIG_H

/**
 * @file link_config.h
 * @brief Common PIO clock divider of all firmwares.
 *
 * Common clock configuration for all firmwares.
 *
 * All boards MUST use the same value. The handshake is fully
 * interlocked (4-phase) and thus in principle independent of the
 * clock, but the STROBE pulses are encoded with a fixed cycle count
 * (nop side 3 [3] = 4 cycles). If the other side runs slower, such a
 * pulse falls below its sampling threshold and a bit is lost.
 *
 * Conversion (system clock 125 MHz):
 *
 *   clkdiv    cycle       STROBE width    expected rate
 *   ------    --------    ------------    -------------
 *   250       2    us     8    us         ~900   pkt/s
 *    25       200  ns     800  ns         ~9000  pkt/s
 *    10       80   ns     320  ns         ~22000 pkt/s
 *     5       40   ns     160  ns         ~45000 pkt/s
 *     2       16   ns     64   ns         ~110000 pkt/s
 *     1       8    ns     32   ns         ~220000 pkt/s
 *
 * The lower limit is not set by the PIO but by the propagation over
 * the jumper wires: pad delay and the two-stage input synchronizer
 * (2 cycles) together already cost several tens of nanoseconds. If
 * the STROBE pulse gets shorter than that sum, lost bits show up
 * again as 'timeouts'.
 *
 * The rates in the table come from the early two-board prototype
 * (one link, no router). In the cube at clkdiv 1 the input stage of
 * a transit node limits to around 75 000 packets/s, because it
 * handles reception and forwarding one after the other
 * (DOCUMENTATION.md).
 *
 * Whoever changes the value has to reflash all 16 boards and should
 * then run the single-path benchmark and a long run.
 */
#define LINK_CLKDIV 1.0f              /**< Clock divider of all PIO state machines */

#endif /* LINK_CONFIG_H */
