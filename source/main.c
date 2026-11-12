#include <stdio.h>

#include "pico/stdlib.h"

#include "packet.h"
#include "report.h"
#include "source_hw.h"

/**
 * @file source/main.c
 * @brief Source, address 0000: startup and choice of the test mode.
 *
 *
 * Which mode runs is decided by CMake, which links exactly one of the
 * files mode_*.c (see cube_firmware() in CMakeLists.txt).
 */

/**
 * @brief Entry point of the source: console, hardware, then the test mode.
 *
 * @return Never returns (mode_run() runs forever).
 */
int main(void)
{
    stdio_init_all();

    /*
     * The source may wait longer for the console than the nodes: it
     * only resets the cube afterwards anyway.
     */
    console_wait(8000);

    printf("\n");
    printf("PIO cube source (node 0000)\n");
    printf("===========================\n");
    printf("Four outputs, no input, no arbitration.\n");
    printf("Sends %u bits per packet (token 0 is consumed here).\n",
           (unsigned) LINK_BITS);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        printf("  D%u: DATA=%2u STROBE=%2u SELECT=%2u READY=%2u\n",
               d, LINK_DATA(d), LINK_STROBE(d),
               LINK_SELECT(d), LINK_READY(d));
    }

    net_init();
    source_init();

    printf("Ready. Cube reset: 'r' on the console (RUN on GP%u).\n",
           (unsigned) PIN_CUBE_RESET);

    mode_run();
}
