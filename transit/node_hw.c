#include "pico/stdlib.h"

#include "packet.h"
#include "node_hw.h"

/**
 * @file node_hw.c
 * @brief Board of a transit node: inputs and outputs from the address.
 *
 * ONE firmware image for all transit nodes. The node address decides
 * which dimensions are inputs and which are outputs; the transport
 * (node_net_<impl>.c) builds on that.
 */

uint input_dim[CUBE_DIMENSIONS];
uint output_dim[CUBE_DIMENSIONS];
uint input_count;
uint output_count;

void node_topology(void)
{
    input_count  = 0;
    output_count = 0;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        if ((NODE_ADDRESS >> d) & 1u) {
            input_dim[input_count++] = d;
        } else {
            output_dim[output_count++] = d;
        }
    }
}
