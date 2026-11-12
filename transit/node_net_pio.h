#ifndef NODE_NET_PIO_H
#define NODE_NET_PIO_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"
#include "node_hw.h"

/**
 * @file node_net_pio.h
 * @brief PIO transport of a transit node: internal pins and the packet
 *        path (inline).
 *
 * Input stages and injector in PIO0, router in PIO1; set up in
 * node_net_pio.c. The router forwards without the CPU; only packets
 * for LOCAL reach its RX FIFO.
 *
 * The router's side-set pair is INT_READY (bit 0) and OUT_STROBE
 * (bit 1), its SET group the SELECT lines from PIN_SEL_BASE -- which is
 * why the output pins in node_hw.h are where they are.
 */

enum {
    PIN_INT_DATA    = 21,
    PIN_INT_STROBE  = 22,
    PIN_INT_READY   = 26,   /* side-set bit 0 of the router */

    /*
     * The shared relay part carries side-set bits of the input stage.
     * The injector has to configure the same side-set FORM, otherwise
     * the state machine would read them as delay.
     *
     * The pin itself is meaningless for it -- its pindir is never set
     * to output, so the writes go nowhere. It still deliberately
     * points to the onboard LED: that one is not on the pin header
     * and can therefore never collide with any wiring. GP1 used to be
     * here -- harmless as long as nothing was connected there, but
     * that is exactly where the UART to the collector sits now.
     */
    PIN_INJECT_SIDESET = 25
};

/**
 * @brief Fetch a locally delivered packet, if there is one.
 *
 * The router builds its word by shifting left; here it arrives in
 * reading order, i.e. with the payload in the low bits.
 *
 * @param word Destination.
 * @return false if the router's RX FIFO is empty.
 */
static inline bool net_receive(uint32_t *word)
{
    if (pio_sm_is_rx_fifo_empty(pio1, 0)) {
        return false;
    }
    *word = reverse32(pio_sm_get(pio1, 0));
    return true;
}

/**
 * @brief Is the injector's FIFO full?
 *
 * Injection goes through the SM after the input stages.
 *
 * @return true if no more packet fits in.
 */
static inline bool net_inject_full(void)
{
    return pio_sm_is_tx_fifo_full(pio0, input_count);
}

/**
 * @brief Inject one packet.
 *
 * @param word Packet word with all token slots from our own; our own
 *             router consumes the first token.
 */
static inline void net_inject(uint32_t word)
{
    pio_sm_put(pio0, input_count, word);
}

#endif /* NODE_NET_PIO_H */
