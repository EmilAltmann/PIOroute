#ifndef SINK_HW_H
#define SINK_HW_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/**
 * @file sink_hw.h
 * @brief Hardware layer of the sink: four receive SMs.
 *
 * Hardware of the sink: four receive SMs, one per input, SM number =
 * dimension. The test modes (mode_*.c) talk to the hardware only
 * through this interface.
 */

#define SINK_PIO pio0                 /**< PIO block of the receive SMs */

/**
 * @brief Load and start the receive SMs.
 */
void sink_init(void);

/**
 * @brief Rearm all four receive SMs (start of slot).
 *
 * Puts the bit count back into the FIFO, because the program reads it
 * only once at startup.
 */
void sink_rearm(void);

/**
 * @brief Fetch a packet from an input, if there is one.
 *
 * The sink shifts right, the word arrives in reading order.
 *
 * @param dim  Input dimension = SM number.
 * @param word Destination.
 * @return false if the FIFO of this input is empty.
 */
static inline bool sink_receive(uint dim, uint32_t *word)
{
    if (pio_sm_is_rx_fifo_empty(SINK_PIO, dim)) {
        return false;
    }
    *word = pio_sm_get(SINK_PIO, dim);
    return true;
}

/**
 * @brief The selected test mode (mode_*.c); never returns.
 */
void mode_run(void);

#endif /* SINK_HW_H */
