#ifndef NET_H
#define NET_H

#include <stdint.h>
#include <stdbool.h>

/**
 * @file net.h
 * @brief Transport layer: what every implementation of the network
 *        has to provide.
 *
 * ============================================================
 * Test modes on top, links underneath
 * ============================================================
 *
 * The test modes (mode_*.c) move packets only through the functions
 * net_*. Underneath, the implementation can be swapped (CMake option
 * CUBE_NET): PIO with routing inside the PIO blocks, or SPI in PIO
 * with forwarding by the CPU (spi: polling, spi-irq: interrupts). Slot plan, RUN line, reports
 * and analysis stay identical -- only that makes the variants
 * comparable.
 *
 * Every role has its own part of the interface, because the roles
 * differ in what they can do, not only in how:
 *
 *   source   net_link_free(dim), net_send(dim, word)  four outputs, one queue each
 *   transit  net_receive(&word), net_inject_full(),   one queue in, one out;
 *            net_inject(word), net_diag()             forwarding is not visible
 *   sink     net_receive(dim, &word)                  four inputs, one queue each
 *
 * Declared in source/source_net.h, transit/node_net.h, sink/sink_net.h.
 * The functions on the packet path are static inline there, so that
 * the transport costs no call.
 *
 * ============================================================
 * Contract (every implementation)
 * ============================================================
 *
 * Packets: 32-bit words with source routing, as in packet.h. Every
 * node with a router consumes its 2-bit token and appends two zeros at
 * the back; the sink consumes none.
 *
 * - FORWARDING is the business of the transport. A transit node's
 *   mode only sees packets whose token says LOCAL (or an invalid
 *   token, which also ends up locally, see 4 in DOCUMENTATION.md), and
 *   only injects its own. Whether the PIO router forwards or a loop on
 *   the CPU, the mode does not notice.
 * - Words arrive in READING ORDER: the payload in the low bits, as the
 *   sender built it, minus the consumed tokens.
 * - Flow control instead of loss: a full queue blocks the sender all
 *   the way back to the source. A packet is only ever lost through a
 *   fault on the line, never by design.
 * - net_rearm() runs at the start of a slot, when nothing is in
 *   flight. It may throw away everything inside the node and must
 *   bring all lines into their idle state.
 * - Order per pair of sender and receiver is preserved (deterministic
 *   routing, one queue per link).
 */

/**
 * @brief Set up the transport and start it.
 *
 * On a transit node node_topology() must have run first.
 */
void net_init(void);

/**
 * @brief Throw away everything in flight inside the node and start
 *        again (start of slot).
 *
 * Only safe in the quiet phase at the start of the slot, when nothing
 * is under way on the links.
 */
void net_rearm(void);

#endif /* NET_H */
