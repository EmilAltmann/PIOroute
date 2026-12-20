#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/gpio.h"

#include "packet.h"
#include "source_hw.h"

/**
 * @file source_hw.c
 * @brief Board of the source: RUN line and console.
 *
 * Source node, address 0000. The four outputs are the transport
 * layer's (source_net_<impl>.c).
 */

/*
 * ============================================================
 * Cube reset over a shared RUN line
 * ============================================================
 *
 * All nodes hang with RUN on one line that this pin pulls down. Two
 * things matter here:
 *
 * OPEN DRAIN. The output value always stays 0; only the DIRECTION is
 * switched. As an input the pin is high impedance and the internal
 * pull-ups of the nodes pull RUN high. If the source actively drove
 * high, it would fight a button pressed at the same time -- and
 * fifteen boards that are in reset right then.
 *
 * THE SOURCE IS NOT ON THE LINE. Otherwise it would reset itself and
 * release the line immediately; the pulse would only be microseconds
 * long. This way it holds the pulse under control and resets its own
 * state in software afterwards.
 */
#define RESET_PULSE_MS   20u          /**< Length of the RUN pulse in ms */

volatile bool source_reset_requested;

/**
 * Counts the resets. Core 1 then puts a marker into the log -- and the
 * analysis strictly needs it: before the reset the clocks of the
 * boards do NOT run in sync, because each one last started at a
 * different time. Lines from before therefore carry slot numbers that
 * have nothing to do with each other. The nodes report anew after the
 * reset anyway; only the source does not restart along and needs this
 * marker.
 */
static volatile uint32_t reset_count;

void source_init(void)
{
    gpio_init(PIN_CUBE_RESET);
    gpio_put(PIN_CUBE_RESET, 0);              /* value is fixed low */
    gpio_set_dir(PIN_CUBE_RESET, GPIO_IN);    /* released */
}

uint64_t source_reset(void)
{
    net_stop();

    gpio_set_dir(PIN_CUBE_RESET, GPIO_OUT);
    sleep_ms(RESET_PULSE_MS);
    gpio_set_dir(PIN_CUBE_RESET, GPIO_IN);

    /*
     * From HERE on time_us_64() counts on the nodes -- but only once
     * they have booted. As measured, they therefore lag the source by
     * around 33 ms, differing by a few ms from board to board
     * (DOCUMENTATION.md, 8.6).
     */
    const uint64_t t0 = time_us_64();

    net_rearm();

    reset_count++;

    return t0;
}

uint32_t source_resets(void)
{
    return reset_count;
}

void source_console(void)
{
    const int cmd = getchar_timeout_us(0);

    if (cmd == 'r' || cmd == 'R') {
        source_reset_requested = true;
    }
}
