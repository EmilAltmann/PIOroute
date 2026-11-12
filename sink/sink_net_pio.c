#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "link_rx.pio.h"
#include "link_config.h"
#include "packet.h"
#include "sink_net.h"

/**
 * @file sink_net_pio.c
 * @brief PIO transport of the sink: setting up and rearming the
 *        receive SMs.
 *
 * Sink node, address 1111.
 *
 * Four inputs, no output. Every packet ends here, so there is nothing
 * to forward -- and thus no shared resource, no arbitration and no
 * token ring. The node consists of four completely independent receive
 * state machines that all run the same program and each write into
 * their own FIFO. The CPU reads them in turn.
 */

static uint sink_offset;              /**< Load address of the link_rx program */

/**
 * @brief Set up and start a receive SM for dimension d.
 *
 * All calls use the same link_rx program; the bit count comes once
 * through the FIFO.
 *
 * @param pio    PIO block.
 * @param sm     State machine.
 * @param offset Load address of the link_rx program.
 * @param dim    Input dimension (canonical pin block).
 */
static void init_rx(PIO pio, uint sm, uint offset, uint dim)
{
    const uint pin_data  = LINK_DATA(dim);
    const uint pin_ready = LINK_READY(dim);

    pio_sm_config config =
        link_rx_program_get_default_config(offset);

    /*
     * IN base = DATA. Then "wait 1 pin 1" hits the STROBE and
     * "wait 1 pin 2" the SELECT of this link.
     */
    sm_config_set_in_pins(&config, pin_data);

    /* Side-set = our own READY. */
    sm_config_set_sideset_pins(&config, pin_ready);

    /*
     * Shift right over the full packet length: the first bit received
     * lands at position 0, nothing needs to be realigned.
     */
    sm_config_set_in_shift(&config, true, false, 32);

    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    pio_gpio_init(pio, pin_ready);

    pio_sm_set_consecutive_pindirs(pio, sm, pin_data, 3, false);
    pio_sm_set_consecutive_pindirs(pio, sm, pin_ready, 1, true);

    /*
     * Pull-down on the inputs: an unconnected line reads as 0. For
     * SELECT that means "no request", for STROBE "no bit" -- the safe
     * idle states.
     */
    for (uint i = 0; i < 3; ++i) {
        gpio_set_pulls(pin_data + i, false, true);
    }

    pio_sm_set_pins_with_mask(pio, sm, 0, 1u << pin_ready);

    pio_sm_init(pio, sm, offset, &config);
    pio_sm_set_enabled(pio, sm, true);

    /* Set the bit count; the program reads it once into Y. */
    pio_sm_put_blocking(pio, sm, LINK_BITS - 1);
}

void net_init(void)
{
    sink_offset = pio_add_program(SINK_PIO, &link_rx_program);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        init_rx(SINK_PIO, d, sink_offset, d);
    }
}

void net_rearm(void)
{
    PIO pio = SINK_PIO;
    const uint offset = sink_offset;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, false);
        pio_sm_clear_fifos(pio, d);
        pio_sm_restart(pio, d);
        pio_sm_set_pins_with_mask(pio, d, 0, 1u << LINK_READY(d));
        pio_sm_exec(pio, d, pio_encode_jmp(offset));

        /*
         * The program reads the bit count once at startup into Y.
         * After jumping back to the start it therefore has to be in the
         * FIFO again.
         */
        pio_sm_put(pio, d, LINK_BITS - 1u);
    }

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, true);
    }
}
