#ifndef NODE_NET_SPI_H
#define NODE_NET_SPI_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"
#include "node_hw.h"

/**
 * @file node_net_spi.h
 * @brief SPI transport of a transit node: forwarding by the CPU.
 *
 * One SPI receiver (spi_slave) per input in SLAVE_PIO, SM i = input i;
 * one SPI master (spi_master) for all outputs in MASTER_PIO, SM 0. Set
 * up in node_net_spi.c.
 *
 * ============================================================
 * The CPU forwards -- in net_receive()
 * ============================================================
 *
 * Every packet that arrives goes through core 0: read the word from
 * the receiver, take the token, either deliver locally or hand it to
 * the master with the output index in place of the token. This happens
 * whenever the mode calls net_receive(), and all modes do that in every
 * pass of their loop. Forwarding thus costs the same CPU the
 * application runs on -- the overhead o of the LogP model, which the
 * comparison with the PIO transport is meant to show (DOCUMENTATION.md,
 * 12.4/12.5).
 *
 * Flow control works as in the PIO transport: if the master's FIFO is
 * full, the word waits in held[] and that input is not read further.
 * Its receiver's FIFO fills up, the receiver stops in front of its
 * PUSH with READY low, and the sender in front of it waits.
 *
 * With CUBE_NET=spi-irq (NET_SPI_IRQ) the same forwarding runs in
 * interrupt handlers instead (node_net_spi.c); net_receive() then
 * only fetches local packets from a ring buffer.
 */

#define SLAVE_PIO  pio0               /**< PIO block of the receivers */
#define MASTER_PIO pio1               /**< PIO block of the SPI master */

#if defined(NET_SPI_IRQ)

/**
 * @brief Fetch a locally delivered packet (spi-irq).
 *
 * The interrupt handlers have forwarded everything else already and
 * put the local packets into a ring buffer; this only takes the next
 * one out.
 *
 * @param word Destination: the packet after our token, in reading
 *             order (as in the PIO transport).
 * @return false if no local packet is there right now.
 */
bool net_receive(uint32_t *word) __attribute__((section(".time_critical.net")));

/** An injected packet waits for room in the master (spi-irq). */
extern volatile bool net_inject_held;

/**
 * @brief Is there no room for an injected packet? (spi-irq)
 *
 * @return true while an injected packet still waits for the master.
 */
static inline bool net_inject_full(void)
{
    return net_inject_held;
}

#else

/**
 * @brief Fetch a locally delivered packet; forwards everything else.
 *
 * Goes over the inputs round robin, forwards what is not for us and
 * returns at the first local packet.
 *
 * @param word Destination: the packet after our token, in reading
 *             order (as in the PIO transport).
 * @return false if no local packet is there right now.
 */
bool net_receive(uint32_t *word) __attribute__((section(".time_critical.net")));

/** Injected packet whose token says LOCAL, waiting for net_receive(). */
extern bool net_loop_full;

/**
 * @brief Is there no room for an injected packet?
 *
 * @return true if the master's FIFO is full (or a looped-back packet
 *         is still waiting).
 */
static inline bool net_inject_full(void)
{
    return net_loop_full || pio_sm_is_tx_fifo_full(MASTER_PIO, 0);
}

#endif

/**
 * @brief Inject one packet.
 *
 * Like net_receive() in RAM (section .time_critical), so that the
 * flash cache does not distort the forwarding.
 *
 * @param word Packet word with all token slots from our own; check
 *             net_inject_full() first.
 */
void net_inject(uint32_t word) __attribute__((section(".time_critical.net")));

#endif /* NODE_NET_SPI_H */
