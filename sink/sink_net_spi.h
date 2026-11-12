#ifndef SINK_NET_SPI_H
#define SINK_NET_SPI_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/**
 * @file sink_net_spi.h
 * @brief SPI transport of the sink: the packet path (inline).
 *
 * Four SPI receivers (spi_slave, common/spi_link.pio) in SINK_PIO, one
 * per input, SM number = dimension. Set up in sink_net_spi.c.
 */

#define SINK_PIO pio0                 /**< PIO block of the receive SMs */

/**
 * @brief Fetch a packet from an input, if there is one.
 *
 * The receiver shifts right, the word arrives in reading order.
 *
 * @param dim  Input dimension = SM number.
 * @param word Destination.
 * @return false if the FIFO of this input is empty.
 */
static inline bool net_receive(uint dim, uint32_t *word)
{
    if (pio_sm_is_rx_fifo_empty(SINK_PIO, dim)) {
        return false;
    }
    *word = pio_sm_get(SINK_PIO, dim);
    return true;
}

#endif /* SINK_NET_SPI_H */
