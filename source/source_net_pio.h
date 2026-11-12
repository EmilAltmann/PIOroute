#ifndef SOURCE_NET_PIO_H
#define SOURCE_NET_PIO_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/**
 * @file source_net_pio.h
 * @brief PIO transport of the source: the packet path (inline).
 *
 * Four send SMs with link_tx in SOURCE_PIO, SM number = dimension of
 * the link. Set up in source_net_pio.c.
 */

#define SOURCE_PIO       pio0         /**< PIO block of the send SMs */

/**
 * @brief Does a link have room for a packet?
 *
 * A packet needs two FIFO slots (bit count and data word).
 *
 * @param dim Dimension of the link = SM number.
 * @return true if at most two of the four slots are occupied.
 */
static inline bool net_link_free(uint dim)
{
    return pio_sm_get_tx_fifo_level(SOURCE_PIO, dim) <= 2u;
}

/**
 * @brief Send one packet.
 *
 * The source consumes T0 itself -- it has already chosen the link --
 * and shifts out the rest. The two padding bits come about by
 * themselves, because zeros move in from the top.
 *
 * @param dim  Dimension of the link = SM number; check net_link_free() first.
 * @param word Packet word with all token slots from T0.
 */
static inline void net_send(uint dim, uint32_t word)
{
    pio_sm_put(SOURCE_PIO, dim, LINK_BITS - 1u);
    pio_sm_put(SOURCE_PIO, dim, word >> TOKEN_BITS);
}

#endif /* SOURCE_NET_PIO_H */
