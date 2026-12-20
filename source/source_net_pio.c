#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "link_tx.pio.h"
#include "link_config.h"
#include "packet.h"
#include "source_net.h"

/**
 * @file source_net_pio.c
 * @brief PIO transport of the source: setting up, rearming and
 *        stopping the four send SMs.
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

static uint source_offset;            /**< Load address of the link_tx program */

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

void net_init(void)
{
    source_offset = pio_add_program(SOURCE_PIO, &link_tx_program);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        init_tx(SOURCE_PIO, d, source_offset, d);
    }
}

/*
 * Rearm the four send SMs.
 *
 * Runs in the quiet phase at the start of the slot, when nothing is
 * in flight anywhere in the network. That is exactly why it is safe:
 * an earlier send watchdog (since removed) was dangerous BECAUSE it
 * struck in the middle of a packet.
 */
void net_rearm(void)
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

void net_stop(void)
{
    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(SOURCE_PIO, d, false);
        pio_sm_clear_fifos(SOURCE_PIO, d);
    }
}
