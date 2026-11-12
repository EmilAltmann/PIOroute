#ifndef SOURCE_NET_SPI_H
#define SOURCE_NET_SPI_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/**
 * @file source_net_spi.h
 * @brief SPI transport of the source: the packet path (inline).
 *
 * Four SPI senders (spi_source, common/spi_link.pio) in SOURCE_PIO, SM
 * number = dimension of the link. Set up in source_net_spi.c.
 */

#define SOURCE_PIO       pio0         /**< PIO block of the send SMs */

/**
 * @brief Does a link have room for a packet?
 *
 * One FIFO word per packet. At most two packets wait per link -- as
 * many as in the PIO transport (two words per packet there), so that
 * the source queues the same in both.
 *
 * @param dim Dimension of the link = SM number.
 * @return true if at most one packet is waiting.
 */
static inline bool net_link_free(uint dim)
{
    return pio_sm_get_tx_fifo_level(SOURCE_PIO, dim) <= 1u;
}

/**
 * @brief Send one packet.
 *
 * The source consumes T0 itself, the sender shifts out the 30 bits
 * after it and two zeros.
 *
 * @param dim  Dimension of the link = SM number; check net_link_free() first.
 * @param word Packet word with all token slots from T0.
 */
static inline void net_send(uint dim, uint32_t word)
{
    pio_sm_put(SOURCE_PIO, dim, word >> TOKEN_BITS);
}

#endif /* SOURCE_NET_SPI_H */
