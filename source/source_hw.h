#ifndef SOURCE_HW_H
#define SOURCE_HW_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/**
 * @file source_hw.h
 * @brief Hardware layer of the source: four send SMs and the RUN line.
 *
 * The test modes (mode_*.c) talk to the hardware only through this
 * interface. SM number = dimension of the link.
 */

#define SOURCE_PIO       pio0         /**< PIO block of the send SMs */
#define PIN_CUBE_RESET   22u          /**< GPIO of the RUN line (open drain) */

/**
 * @brief Load and start the send SMs, release the RUN line.
 */
void source_init(void);

/**
 * @brief Rearm all four send SMs (start of slot).
 *
 * Runs in the quiet phase at the start of the slot, when nothing is in
 * flight anywhere in the network. That is exactly why it is safe.
 */
void source_rearm(void);

/**
 * @brief Reset the cube over the RUN line.
 *
 * Stops the send SMs, pulls RUN for RESET_PULSE_MS, releases it and
 * rearms the send SMs.
 *
 * @return Zero point of the node clocks in the source's time base
 *         (time_us_64() at release).
 */
uint64_t source_reset(void);

/**
 * @brief How often source_reset() ran.
 *
 * @return Number of resets since startup -- for the restart marker in
 *         the log.
 */
uint32_t source_resets(void);

/**
 * @brief Core 1: read the console; an 'r' requests a cube reset.
 */
void source_console(void);

/** Set by core 1 when a reset was requested over the console. */
extern volatile bool source_reset_requested;

/**
 * @brief Core 0: is there a reset request? Takes it in the process.
 *
 * @return true exactly once per request.
 */
static inline bool source_take_reset_request(void)
{
    if (!source_reset_requested) {
        return false;
    }
    source_reset_requested = false;
    return true;
}

/**
 * @brief Does a link have room for a packet?
 *
 * A packet needs two FIFO slots (bit count and data word).
 *
 * @param dim Dimension of the link = SM number.
 * @return true if at most two of the four slots are occupied.
 */
static inline bool source_link_free(uint dim)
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
 * @param dim  Dimension of the link = SM number; check source_link_free() first.
 * @param word Packet word with all token slots from T0.
 */
static inline void source_send(uint dim, uint32_t word)
{
    pio_sm_put(SOURCE_PIO, dim, LINK_BITS - 1u);
    pio_sm_put(SOURCE_PIO, dim, word >> TOKEN_BITS);
}

/**
 * @brief The selected test mode (mode_*.c); never returns.
 */
void mode_run(void);

#endif /* SOURCE_HW_H */
