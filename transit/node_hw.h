#ifndef NODE_HW_H
#define NODE_HW_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/**
 * @file node_hw.h
 * @brief Hardware layer of a transit node.
 *
 * Hardware of a transit node: input stages and injector in PIO0,
 * router in PIO1. The test modes (mode_*.c) talk to the hardware only
 * through this interface.
 */

#ifndef NODE_ADDRESS
#define NODE_ADDRESS 0x3              /**< Address of this node (set by CMake per image) */
#endif

enum {
    PIN_SEL_BASE    = 18,   /* SET group, up to three outputs */
    PIN_INT_DATA    = 21,
    PIN_INT_STROBE  = 22,
    PIN_INT_READY   = 26,   /* side-set bit 0 of the router */
    PIN_OUT_STROBE  = 27,   /* side-set bit 1 of the router */
    PIN_OUT_DATA    = 28,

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

extern uint input_dim[CUBE_DIMENSIONS];   /**< input dimensions, ascending */
extern uint output_dim[CUBE_DIMENSIONS];  /**< output dimensions, ascending */
extern uint input_count;                  /**< number of inputs = injector SM */
extern uint output_count;                 /**< number of outputs = LOCAL token */

/**
 * @brief Derive inputs and outputs from the address.
 *
 * Inputs are the set bits, outputs the unset ones. Fills input_dim,
 * output_dim, input_count and output_count.
 */
void node_topology(void);

/**
 * @brief Load and start router, input stages and injector.
 *
 * Sets the input pins to pull-down, loads the router with its patched
 * jump table into PIO1, the input stages and injector into PIO0 and
 * puts exactly one token into the ring. Call node_topology() first.
 */
void node_init(void);

/**
 * @brief Rearm everything (start of slot).
 *
 * Input stages, injector, router and arbitration token. Safe, because
 * nothing is in flight at the start of the slot.
 */
void node_rearm(void);

/**
 * @brief Program counters of all state machines in one word (diagnostics).
 *
 * @return Bits 0..23: SM0..SM3 with 6 bits each (PC relative to the
 *         input stage, injector in its own prologue as 32 + PC),
 *         bits 24..29: router PC.
 */
uint32_t node_pcs(void);

/**
 * @brief Fetch a locally delivered packet, if there is one.
 *
 * The router builds its word by shifting left; here it arrives in
 * reading order, i.e. with the payload in the low bits.
 *
 * @param word Destination.
 * @return false if the router's RX FIFO is empty.
 */
static inline bool node_receive(uint32_t *word)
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
static inline bool node_inject_full(void)
{
    return pio_sm_is_tx_fifo_full(pio0, input_count);
}

/**
 * @brief Inject one packet.
 *
 * @param word Packet word with all token slots from our own; our own
 *             router consumes the first token.
 */
static inline void node_inject(uint32_t word)
{
    pio_sm_put(pio0, input_count, word);
}

/**
 * @brief The selected test mode (mode_*.c); never returns.
 */
void mode_run(void);

#endif /* NODE_HW_H */
