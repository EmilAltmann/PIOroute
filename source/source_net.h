#ifndef SOURCE_NET_H
#define SOURCE_NET_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"

#include "net.h"
#include "packet.h"

/**
 * @file source_net.h
 * @brief Transport layer of the source: four outputs, one queue each.
 *
 * Besides net_init() and net_rearm() (net.h) the source has:
 *
 * - net_link_free(dim): does the queue of output dim have room for a
 *   packet? (static inline, from the implementation)
 * - net_send(dim, word): send a packet on output dim. The word carries
 *   all token slots from T0; the source consumes T0 itself, it has
 *   chosen the output after all. (static inline)
 * - net_stop(): stop all outputs, for the cube reset.
 *
 * The output is chosen by the mode, not by the transport: the source
 * has one queue per output, so a full link does not hold up the
 * others.
 */

/**
 * @brief Stop all outputs and empty their queues (cube reset).
 *
 * net_rearm() starts them again.
 */
void net_stop(void);

#if defined(NET_PIO)
#include "source_net_pio.h"
#elif defined(NET_SPI)
#include "source_net_spi.h"
#else
#error "No transport selected (CMake option CUBE_NET)"
#endif

#endif /* SOURCE_NET_H */
