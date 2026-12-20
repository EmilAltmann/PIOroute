#ifndef NODE_NET_H
#define NODE_NET_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"

#include "net.h"
#include "packet.h"

/**
 * @file node_net.h
 * @brief Transport layer of a transit node: one queue in, one out.
 *
 * Besides net_init() and net_rearm() (net.h) a transit node has:
 *
 * - net_receive(&word): fetch a packet delivered locally, if there is
 *   one; in reading order, the tokens up to and including our own
 *   consumed. (static inline, from the implementation)
 * - net_inject_full(): is the injection queue full? (static inline)
 * - net_inject(word): inject a packet. The word carries all token
 *   slots from our own; the transport routes it like any other.
 *   (static inline)
 * - net_diag(): a diagnostic word of the implementation.
 *
 * Forwarding happens inside the transport and is not visible here.
 * Call node_topology() before net_init().
 */

/**
 * @brief Diagnostic word of the transport, for the reports.
 *
 * The modes print it as pc_error / pc_end (WLNODE, NTDUT) without
 * interpreting it.
 *
 * @return Implementation specific, see node_net_<impl>.c (PIO:
 *         program counters of all state machines).
 */
uint32_t net_diag(void);

#if defined(CYCLES) && CYCLES
#define NET_WORDS_UNKNOWN UINT32_MAX  /**< the transport does not see its words (PIO) */

/**
 * @brief Words the transport handled on the CPU (cycle accounting, cycles.h).
 */
typedef struct {
    uint32_t fwd;                     /**< forwarded to an output */
    uint32_t local;                   /**< delivered locally */
} net_words_t;

/**
 * @brief Words since the last call, counters back to zero.
 *
 * @return The counts; ::NET_WORDS_UNKNOWN in both if the CPU does not
 *         see them (PIO: the router forwards by itself).
 */
net_words_t net_words_take(void);
#endif

#if defined(NET_PIO)
#include "node_net_pio.h"
#elif defined(NET_SPI)
#include "node_net_spi.h"
#else
#error "No transport selected (CMake option CUBE_NET)"
#endif

#endif /* NODE_NET_H */
