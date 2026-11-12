#ifndef NODE_HW_H
#define NODE_HW_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"

#include "packet.h"

/**
 * @file node_hw.h
 * @brief Board of a transit node: address, topology, output wiring.
 *
 * The test modes (mode_*.c) talk to the hardware only through this
 * interface and the transport layer (node_net.h, included at the end,
 * because it builds on the topology).
 */

#ifndef NODE_ADDRESS
#define NODE_ADDRESS 0x3              /**< Address of this node (set by CMake per image) */
#endif

/*
 * Wiring of the outputs (DOCUMENTATION.md, 2): all outputs share DATA
 * and STROBE, only SELECT is per output. READY of an output sits on
 * the canonical pin of its dimension (LINK_READY).
 */
enum {
    PIN_SEL_BASE    = 18,   /* SELECT of output i on PIN_SEL_BASE + i */
    PIN_OUT_STROBE  = 27,
    PIN_OUT_DATA    = 28
};

extern uint input_dim[CUBE_DIMENSIONS];   /**< input dimensions, ascending */
extern uint output_dim[CUBE_DIMENSIONS];  /**< output dimensions, ascending */
extern uint input_count;                  /**< number of inputs */
extern uint output_count;                 /**< number of outputs = LOCAL token */

/**
 * @brief Derive inputs and outputs from the address.
 *
 * Inputs are the set bits, outputs the unset ones. Fills input_dim,
 * output_dim, input_count and output_count.
 */
void node_topology(void);

/**
 * @brief The selected test mode (mode_*.c); never returns.
 */
void mode_run(void);

#include "node_net.h"

#endif /* NODE_HW_H */
