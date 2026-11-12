#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "spi_link.h"
#include "spi_master.pio.h"
#include "link_config.h"
#include "packet.h"
#include "node_hw.h"

/**
 * @file node_net_spi.c
 * @brief SPI transport of a transit node: receivers, master, and the
 *        forwarding by the CPU.
 *
 * Pins as in the PIO transport (DOCUMENTATION.md, 2): the inputs on
 * their canonical blocks, the outputs on the shared OUT_DATA (MOSI) and
 * OUT_STROBE (SCK) plus SELECT_i (CS_i). The internal-link pins 21, 22
 * and 26 stay unused inputs.
 */

static uint slave_offset;             /**< Load address of spi_slave in SLAVE_PIO */

/** Per input: word for the master that did not fit yet (output index in bits 0-1). */
static uint32_t held[CUBE_DIMENSIONS];
static uint32_t held_mask;            /**< bit i: held[i] is waiting */
static uint rr;                       /**< input that net_receive() starts with */

bool net_loop_full;
static uint32_t loop_word;            /**< injected packet for LOCAL (net_loop_full) */

/**
 * @brief Load the master at address 0, with the READY pin of every
 *        output patched into its WAIT.
 */
static void load_master(void)
{
    static uint16_t patched[32];

    static const uint16_t wait_at[3] = {
        spi_master_offset_out_a,
        spi_master_offset_out_b,
        spi_master_offset_out_c
    };

    for (uint i = 0; i < spi_master_program.length; ++i) {
        patched[i] = spi_master_program_instructions[i];
    }

    /* Only the lower five bits of WAIT GPIO carry the pin number. */
    for (uint i = 0; i < output_count; ++i) {
        patched[wait_at[i]] = (patched[wait_at[i]] & (uint16_t) ~0x1Fu) |
                              (uint16_t) LINK_READY(output_dim[i]);
    }

    printf("SPI master: wait GPIO per output:");
    for (uint i = 0; i < output_count; ++i) {
        printf(" T%u->D%u=GP%u", i, output_dim[i],
               (unsigned) (patched[wait_at[i]] & 0x1Fu));
    }
    printf("\n");

    pio_program_t prog = spi_master_program;
    prog.instructions = patched;
    pio_add_program_at_offset(MASTER_PIO, &prog, 0);
}

/**
 * @brief Set up and start the master SM.
 */
static void init_master(void)
{
    pio_sm_config config = spi_master_program_get_default_config(0);

    sm_config_set_out_pins(&config, PIN_OUT_DATA, 1);
    sm_config_set_set_pins(&config, PIN_SEL_BASE, 3);
    sm_config_set_sideset_pins(&config, PIN_OUT_STROBE);

    /* LSB first: OUT PC takes the output index from bits 0-1. */
    sm_config_set_out_shift(&config, true, false, 32);
    sm_config_set_clkdiv(&config, SPI_CLKDIV);

    pio_gpio_init(MASTER_PIO, PIN_OUT_DATA);
    pio_gpio_init(MASTER_PIO, PIN_OUT_STROBE);
    for (uint i = 0; i < 3; ++i) {
        pio_gpio_init(MASTER_PIO, PIN_SEL_BASE + i);
    }

    pio_sm_set_consecutive_pindirs(MASTER_PIO, 0, PIN_SEL_BASE, 3, true);
    pio_sm_set_consecutive_pindirs(MASTER_PIO, 0, PIN_OUT_STROBE, 2, true);
    pio_sm_set_pins_with_mask(MASTER_PIO, 0, 0,
                              (7u << PIN_SEL_BASE) |
                              (1u << PIN_OUT_STROBE) |
                              (1u << PIN_OUT_DATA));

    pio_sm_init(MASTER_PIO, 0, spi_master_offset_entry, &config);
    pio_sm_set_enabled(MASTER_PIO, 0, true);
}

void net_init(void)
{
    /* READY of the outputs: inputs with pull-down ("not free"). */
    for (uint i = 0; i < output_count; ++i) {
        const uint pin = LINK_READY(output_dim[i]);

        gpio_init(pin);
        gpio_set_dir(pin, GPIO_IN);
        gpio_set_pulls(pin, false, true);
    }

    load_master();
    init_master();

    slave_offset = pio_add_program(SLAVE_PIO, &spi_slave_program);
    for (uint i = 0; i < input_count; ++i) {
        spi_slave_init(SLAVE_PIO, i, slave_offset, input_dim[i]);
    }

    held_mask = 0;
    net_loop_full = false;
    rr = 0;
}

void net_rearm(void)
{
    for (uint i = 0; i < input_count; ++i) {
        pio_sm_set_enabled(SLAVE_PIO, i, false);
    }
    pio_sm_set_enabled(MASTER_PIO, 0, false);

    for (uint i = 0; i < input_count; ++i) {
        spi_slave_reset(SLAVE_PIO, i, slave_offset, input_dim[i]);
    }

    pio_sm_clear_fifos(MASTER_PIO, 0);
    pio_sm_restart(MASTER_PIO, 0);
    pio_sm_clkdiv_restart(MASTER_PIO, 0);
    pio_sm_set_pins_with_mask(MASTER_PIO, 0, 0,
                              (7u << PIN_SEL_BASE) |
                              (1u << PIN_OUT_STROBE) |
                              (1u << PIN_OUT_DATA));
    pio_sm_exec(MASTER_PIO, 0, pio_encode_jmp(spi_master_offset_entry));

    held_mask = 0;
    net_loop_full = false;
    rr = 0;

    pio_sm_set_enabled(MASTER_PIO, 0, true);
    for (uint i = 0; i < input_count; ++i) {
        pio_sm_set_enabled(SLAVE_PIO, i, true);
    }
}

/*
 * Forwarding. In RAM (attribute at the declaration in node_net_spi.h),
 * like the routing of the PIO transport, which does not depend on the
 * flash cache either.
 *
 * The token sits MSB first in bits 0-1 (packet.h); token index ==
 * output index. Index >= output_count is LOCAL -- the invalid ones
 * included, as with the PIO router, so that a broken packet ends up
 * visibly at the mode.
 */
bool net_receive(uint32_t *word)
{
    if (net_loop_full) {
        *word = loop_word >> TOKEN_BITS;
        net_loop_full = false;
        return true;
    }

    for (uint n = 0; n < input_count; ++n) {
        const uint i = (rr + n < input_count) ? rr + n : rr + n - input_count;
        const uint32_t bit = 1u << i;

        if (held_mask & bit) {
            if (pio_sm_is_tx_fifo_full(MASTER_PIO, 0)) {
                continue;
            }
            pio_sm_put(MASTER_PIO, 0, held[i]);
            held_mask &= ~bit;
        }

        while (!pio_sm_is_rx_fifo_empty(SLAVE_PIO, i)) {
            const uint32_t w = pio_sm_get(SLAVE_PIO, i);
            const uint t = reverse_token(w & 3u);

            if (t >= output_count) {
                *word = w >> TOKEN_BITS;
                rr = (i + 1u < input_count) ? i + 1u : 0u;
                return true;
            }

            const uint32_t m = (w & ~3u) | t;

            if (pio_sm_is_tx_fifo_full(MASTER_PIO, 0)) {
                held[i] = m;
                held_mask |= bit;
                break;
            }
            pio_sm_put(MASTER_PIO, 0, m);
        }
    }

    return false;
}

void net_inject(uint32_t word)
{
    const uint t = reverse_token(word & 3u);

    if (t >= output_count) {
        loop_word = word;
        net_loop_full = true;
        return;
    }
    pio_sm_put(MASTER_PIO, 0, (word & ~3u) | t);
}

/*
 * Diagnostic word, laid out like the one of the PIO transport:
 *   bits 0..23   receivers SM0..SM3, PC relative to spi_slave (0..7)
 *   bits 24..29  master PC (absolute, the program sits at 0)
 *   bit 30       a word is held back for the master
 * spi_slave PCs: 0 waits for CS low, 1 idle (READY high), 2..6 in the
 * middle of a packet, 7 in front of the PUSH (FIFO full).
 * spi_master PCs: 3 waits for a word, 5/8/11 waits for READY of output
 * 0/1/2, 13..15 bit loop, 16 releases CS.
 */
uint32_t net_diag(void)
{
    uint32_t v = 0;

    for (uint i = 0; i < input_count; ++i) {
        v |= (uint32_t) ((pio_sm_get_pc(SLAVE_PIO, i) - slave_offset) & 63u)
             << (6u * i);
    }

    v |= (uint32_t) (pio_sm_get_pc(MASTER_PIO, 0) & 63u) << 24;

    return v | (held_mask ? 1u << 30 : 0u);
}
