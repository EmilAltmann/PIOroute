#ifndef SOURCE_HW_H
#define SOURCE_HW_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"

#include "packet.h"
#include "source_net.h"

/**
 * @file source_hw.h
 * @brief Board of the source: RUN line and console.
 *
 * The test modes (mode_*.c) talk to the hardware only through this
 * interface and the transport layer (source_net.h, included here).
 */

#define PIN_CUBE_RESET   22u          /**< GPIO of the RUN line (open drain) */

/**
 * @brief Set up the RUN line, released.
 */
void source_init(void);

/**
 * @brief Reset the cube over the RUN line.
 *
 * Stops the outputs (net_stop()), pulls RUN for RESET_PULSE_MS,
 * releases it and rearms the outputs (net_rearm()).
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
 * @brief The selected test mode (mode_*.c); never returns.
 */
void mode_run(void);

#endif /* SOURCE_HW_H */
