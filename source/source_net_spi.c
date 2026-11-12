#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "spi_link.h"
#include "packet.h"
#include "source_net.h"

/**
 * @file source_net_spi.c
 * @brief SPI transport of the source: setting up, rearming and
 *        stopping the four SPI senders.
 *
 * One spi_source SM per output on the canonical pins of its dimension
 * (DATA = MOSI, STROBE = SCK, SELECT = CS, READY in), all with the same
 * program.
 */

static uint source_offset;            /**< Load address of the spi_source program */

void net_init(void)
{
    source_offset = pio_add_program(SOURCE_PIO, &spi_source_program);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        spi_source_init(SOURCE_PIO, d, source_offset, d);
    }
}

void net_rearm(void)
{
    PIO pio = SOURCE_PIO;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, false);
        pio_sm_clear_fifos(pio, d);
        pio_sm_restart(pio, d);
        pio_sm_clkdiv_restart(pio, d);

        /* MOSI, SCK, CS low: idle. */
        pio_sm_set_pins_with_mask(pio, d, 0, 7u << LINK_DATA(d));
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
