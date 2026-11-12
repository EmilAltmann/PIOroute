#ifndef SPI_LINK_H
#define SPI_LINK_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "spi_link.pio.h"
#include "link_config.h"
#include "packet.h"

/**
 * @file spi_link.h
 * @brief SPI transport: setting up the receiver and the source sender
 *        (common/spi_link.pio), shared by source, transit and sink.
 *
 * Only for CUBE_NET=spi. The pins are the canonical block of the
 * dimension (packet.h): DATA = MOSI, STROBE = SCK, SELECT = CS,
 * READY = flow control.
 */

/**
 * @brief Set up and start an SPI receiver for input dimension dim.
 *
 * @param pio    PIO block.
 * @param sm     State machine.
 * @param offset Load address of spi_slave.
 * @param dim    Input dimension (canonical pin block).
 */
static inline void spi_slave_init(PIO pio, uint sm, uint offset, uint dim)
{
    const uint pin_data  = LINK_DATA(dim);
    const uint pin_ready = LINK_READY(dim);

    pio_sm_config config = spi_slave_program_get_default_config(offset);

    /* IN base = MOSI; pin 1 = SCK, pin 2 = CS. */
    sm_config_set_in_pins(&config, pin_data);
    sm_config_set_sideset_pins(&config, pin_ready);

    /* JMP PIN = CS: confirms the select before the packet starts. */
    sm_config_set_jmp_pin(&config, LINK_SELECT(dim));

    /* First bit at position 0, push by hand after 32 bits. */
    sm_config_set_in_shift(&config, true, false, 32);
    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    /* Pull-down: an unconnected sender reads as idle, CS as "not me". */
    for (uint i = 0; i < 3; ++i) {
        gpio_init(pin_data + i);
        gpio_set_dir(pin_data + i, GPIO_IN);
        gpio_set_pulls(pin_data + i, false, true);
    }

    pio_gpio_init(pio, pin_ready);
    pio_sm_set_consecutive_pindirs(pio, sm, pin_data, 3, false);
    pio_sm_set_consecutive_pindirs(pio, sm, pin_ready, 1, true);
    pio_sm_set_pins_with_mask(pio, sm, 0, 1u << pin_ready);

    pio_sm_init(pio, sm, offset + spi_slave_offset_entry, &config);
    pio_sm_set_enabled(pio, sm, true);
}

/**
 * @brief Bring a stopped SPI receiver back to its start.
 *
 * Empties its FIFO, READY low, jumps to the entry. Does not enable it.
 *
 * @param pio    PIO block.
 * @param sm     State machine.
 * @param offset Load address of spi_slave.
 * @param dim    Input dimension.
 */
static inline void spi_slave_reset(PIO pio, uint sm, uint offset, uint dim)
{
    pio_sm_clear_fifos(pio, sm);
    pio_sm_restart(pio, sm);
    pio_sm_set_pins_with_mask(pio, sm, 0, 1u << LINK_READY(dim));
    pio_sm_exec(pio, sm, pio_encode_jmp(offset + spi_slave_offset_entry));
}

/**
 * @brief Set up and start an SPI sender of the source for dimension dim.
 *
 * @param pio    PIO block.
 * @param sm     State machine.
 * @param offset Load address of spi_source.
 * @param dim    Output dimension (canonical pin block).
 */
static inline void spi_source_init(PIO pio, uint sm, uint offset, uint dim)
{
    const uint pin_data  = LINK_DATA(dim);
    const uint pin_ready = LINK_READY(dim);

    pio_sm_config config = spi_source_program_get_default_config(offset);

    sm_config_set_out_pins(&config, pin_data, 1);
    sm_config_set_set_pins(&config, LINK_SELECT(dim), 1);
    sm_config_set_sideset_pins(&config, LINK_STROBE(dim));
    sm_config_set_in_pins(&config, pin_ready);

    /* LSB first, one word per packet, PULL by hand. */
    sm_config_set_out_shift(&config, true, false, 32);
    sm_config_set_clkdiv(&config, SPI_CLKDIV);

    for (uint i = 0; i < 3; ++i) {
        pio_gpio_init(pio, pin_data + i);
    }
    pio_sm_set_consecutive_pindirs(pio, sm, pin_data, 3, true);
    pio_sm_set_consecutive_pindirs(pio, sm, pin_ready, 1, false);

    /* READY comes from the neighbour; without one: "not free". */
    gpio_set_pulls(pin_ready, false, true);

    pio_sm_set_pins_with_mask(pio, sm, 0, 7u << pin_data);

    pio_sm_init(pio, sm, offset, &config);
    pio_sm_set_enabled(pio, sm, true);
}

#endif /* SPI_LINK_H */
