#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "link_tx.pio.h"
#include "link_config.h"
#include "packet.h"
#include "source_hw.h"

/**
 * @file source_hw.c
 * @brief Hardware layer of the source: send SMs and RUN line.
 *
 * Source node, address 0000.
 *
 * No input, four outputs. So there is no shared resource -- and
 * consequently no arbitration, no token ring and no internal link.
 * The node simply consists of four independent send state machines
 * that all run the same program and differ only in their pin bases.
 *
 * Unlike a transit stage, the source does NOT share DATA and STROBE
 * across its outputs. The reason is convenience, not necessity:
 * without sharing there is no need for a common bit loop and thus no
 * instruction acrobatics. From the neighbour's point of view the link
 * looks identical.
 *
 * The CPU consumes the first routing token itself -- it computes the
 * route anyway -- and pushes the rest into the FIFO of the chosen
 * state machine.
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

static uint source_offset;            /**< Load address of the link_tx program */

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

/**
 * @brief Set up and start a send SM for dimension d.
 *
 * All calls use the same link_tx program; everything link specific is
 * in the pin bases.
 *
 * @param pio    PIO block.
 * @param sm     State machine.
 * @param offset Load address of the link_tx program.
 * @param dim    Dimension of the link (canonical pin block).
 */
static void init_tx(PIO pio, uint sm, uint offset, uint dim)
{
    const uint pin_data   = LINK_DATA(dim);
    const uint pin_strobe = LINK_STROBE(dim);
    const uint pin_ready  = LINK_READY(dim);

    pio_sm_config config =
        link_tx_program_get_default_config(offset);

    sm_config_set_out_pins(&config, pin_data, 1);

    /* Side-set = STROBE (bit 0) and SELECT (bit 1). */
    sm_config_set_sideset_pins(&config, pin_strobe);

    /* IN base = own READY, so that WAIT ... PIN 0 fits. */
    sm_config_set_in_pins(&config, pin_ready);

    sm_config_set_out_shift(&config, true, true, 32);
    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    /* We drive DATA, STROBE and SELECT. */
    pio_gpio_init(pio, pin_data);
    pio_gpio_init(pio, pin_strobe);
    pio_gpio_init(pio, LINK_SELECT(dim));

    pio_sm_set_consecutive_pindirs(pio, sm, pin_data, 3, true);
    pio_sm_set_consecutive_pindirs(pio, sm, pin_ready, 1, false);

    /* READY comes from the neighbour; without a neighbour that means
     * "not ready", not "floating". */
    gpio_set_pulls(pin_ready, false, true);

    pio_sm_set_pins_with_mask(
        pio, sm, 0,
        (1u << pin_data) | (3u << pin_strobe)
    );

    pio_sm_init(pio, sm, offset, &config);
    pio_sm_set_enabled(pio, sm, true);
}

void source_init(void)
{
    source_offset = pio_add_program(SOURCE_PIO, &link_tx_program);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        init_tx(SOURCE_PIO, d, source_offset, d);
    }

    gpio_init(PIN_CUBE_RESET);
    gpio_put(PIN_CUBE_RESET, 0);              /* value is fixed low */
    gpio_set_dir(PIN_CUBE_RESET, GPIO_IN);    /* released */
}

/*
 * Rearm the four send SMs.
 *
 * Runs in the quiet phase at the start of the slot, when nothing is
 * in flight anywhere in the network. That is exactly why it is safe:
 * the abandoned send watchdog was dangerous BECAUSE it struck in the
 * middle of a packet.
 */
void source_rearm(void)
{
    PIO pio = SOURCE_PIO;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, false);
        pio_sm_clear_fifos(pio, d);
        pio_sm_restart(pio, d);

        pio_sm_set_pins_with_mask(
            pio, d, 0,
            (1u << LINK_DATA(d)) | (3u << LINK_STROBE(d))
        );

        pio_sm_exec(pio, d, pio_encode_jmp(source_offset));
    }

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, true);
    }
}

uint64_t source_reset(void)
{
    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(SOURCE_PIO, d, false);
        pio_sm_clear_fifos(SOURCE_PIO, d);
    }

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

    source_rearm();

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
