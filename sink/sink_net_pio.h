#ifndef SINK_NET_PIO_H
#define SINK_NET_PIO_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/**
 * @file sink_net_pio.h
 * @brief PIO transport of the sink: the packet path (inline).
 *
 * Four receive SMs with link_rx in SINK_PIO, one per input, SM number
 * = dimension. Set up in sink_net_pio.c.
 */

#define SINK_PIO pio0                 /**< PIO block of the receive SMs */

/**
 * @brief Fetch a packet from an input, if there is one.
 *
 * The sink shifts right, the word arrives in reading order.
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

#endif /* SINK_NET_PIO_H */
