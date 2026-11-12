#ifndef SINK_HW_H
#define SINK_HW_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"

#include "packet.h"
#include "sink_net.h"

/**
 * @file sink_hw.h
 * @brief Board of the sink.
 *
 * The sink has nothing besides its four inputs; they are the transport
 * layer's (sink_net.h, included here). The test modes (mode_*.c) talk
 * to the hardware only through it.
 */

/**
 * @brief The selected test mode (mode_*.c); never returns.
 */
void mode_run(void);

#endif /* SINK_HW_H */
