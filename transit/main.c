#include <stdio.h>

#include "pico/stdlib.h"

#include "packet.h"
#include "report.h"
#include "node_hw.h"

/**
 * @file transit/main.c
 * @brief Transit node: startup and choice of the test mode.
 *
 *
 * Which mode runs is decided by CMake, which links exactly one of the
 * files mode_*.c (see cube_firmware() in CMakeLists.txt).
 */

/**
 * @brief Entry point of the transit nodes: console, hardware, then the test mode.
 *
 * @return Never returns (mode_run() runs forever).
 */
int main(void)
{
    stdio_init_all();

    node_topology();

    /*
     * Wait only briefly: after a cube reset the nodes have to be
     * ready first, slot 0 begins a few seconds later.
     */
    console_wait(1500);

    printf("\n");
    printf("PIO cube transit (node %u%u%u%u)\n",
           (NODE_ADDRESS >> 3) & 1u, (NODE_ADDRESS >> 2) & 1u,
           (NODE_ADDRESS >> 1) & 1u, NODE_ADDRESS & 1u);
    printf("============================\n");
    printf("%u inputs, %u outputs, packet %u bits\n",
           input_count, output_count, (unsigned) LINK_BITS);

    printf("Tokens of this node:\n");
    for (uint t = 0; t < output_count; ++t) {
        printf("  %u -> D%u  (SELECT=%u, READY=%u)\n",
               t, output_dim[t],
               PIN_SEL_BASE + t, LINK_READY(output_dim[t]));
    }
    printf("  %u -> LOCAL\n", output_count);

    printf("Inputs:\n");
    for (uint i = 0; i < input_count; ++i) {
        const uint d = input_dim[i];
        printf("  D%u: DATA=%2u STROBE=%2u SELECT=%2u READY=%2u\n",
               d, LINK_DATA(d), LINK_STROBE(d),
               LINK_SELECT(d), LINK_READY(d));
    }
    printf("Shared output: DATA=%u STROBE=%u\n",
           PIN_OUT_DATA, PIN_OUT_STROBE);

    node_init();

    printf("Ready.\n");

    mode_run();
}
