#ifndef SINK_NET_H
#define SINK_NET_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"

#include "net.h"
#include "packet.h"

/**
 * @file sink_net.h
 * @brief Transport layer of the sink: four inputs, one queue each.
 *
 * Besides net_init() and net_rearm() (net.h) the sink has:
 *
 * - net_receive(dim, &word): fetch a packet from input dim, if there
 *   is one. (static inline, from the implementation)
 *
 * The sink has no router and consumes no token. Per input, because
 * the modes check on which input a packet arrived.
 */

#if defined(NET_PIO)
#include "sink_net_pio.h"
#elif defined(NET_SPI)
#include "sink_net_spi.h"
#else
#error "No transport selected (CMake option CUBE_NET)"
#endif

#endif /* SINK_NET_H */
