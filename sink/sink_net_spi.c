#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "spi_link.h"
#include "packet.h"
#include "sink_net.h"

/**
 * @file sink_net_spi.c
 * @brief SPI transport of the sink: setting up and rearming the four
 *        SPI receivers.
 *
 * One spi_slave SM per input, each with its own FIFO; the CPU reads
 * them in turn, as with the PIO transport.
 */

static uint sink_offset;              /**< Load address of the spi_slave program */

void net_init(void)
{
    sink_offset = pio_add_program(SINK_PIO, &spi_slave_program);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        spi_slave_init(SINK_PIO, d, sink_offset, d);
    }
}

void net_rearm(void)
{
    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(SINK_PIO, d, false);
        spi_slave_reset(SINK_PIO, d, sink_offset, d);
    }

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(SINK_PIO, d, true);
    }
}
