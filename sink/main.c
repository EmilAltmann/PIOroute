#include <stdio.h>

#include "pico/stdlib.h"

#include "packet.h"
#include "report.h"
#include "sink_hw.h"

/**
 * @file sink/main.c
 * @brief Sink, address 1111: startup and choice of the test mode.
 *
 *
 * Which mode runs is decided by CMake, which links exactly one of the
 * files mode_*.c (see cube_firmware() in CMakeLists.txt).
 */

/**
 * @brief Entry point of the sink: console, hardware, then the test mode.
 *
 * @return Never returns (mode_run() runs forever).
 */
int main(void)
{
    stdio_init_all();

    /* Short: slot 0 begins a few seconds after the reset. */
    console_wait(1200);

    printf("\n");
    printf("PIO cube sink (node 1111)\n");
    printf("=========================\n");
    printf("Four inputs, no output, no arbitration.\n");

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        printf("  D%u: DATA=%2u STROBE=%2u SELECT=%2u READY=%2u\n",
               d, LINK_DATA(d), LINK_STROBE(d),
               LINK_SELECT(d), LINK_READY(d));
    }

    sink_init();

    printf("Ready.\n");

    mode_run();
}
