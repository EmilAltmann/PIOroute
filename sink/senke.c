#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "link_rx.pio.h"
#include "link_config.h"
#include "packet.h"
#include "senke.h"

/**
 * @file senke.c
 * @brief Hardware-Schicht der Senke: Empfangs-SMs einrichten und neu
 *        aufsetzen.
 *
 * Senkenknoten, Adresse 1111.
 *
 * Vier Eingaenge, kein Ausgang. Jedes Paket endet hier, es gibt
 * also nichts weiterzuleiten -- und damit keine geteilte Ressource,
 * keine Arbitrierung und keinen Token-Ring. Der Knoten besteht aus
 * vier voellig unabhaengigen Empfangs-State-Machines, die alle
 * dasselbe Programm ausfuehren und jede in ihre eigene FIFO
 * schreiben. Die CPU liest reihum.
 */

static uint senke_offset;             /**< Ladeadresse des Programms link_rx */

/**
 * @brief Eine Empfangs-SM fuer Dimension d einrichten und starten.
 *
 * Alle Aufrufe benutzen dasselbe Programm link_rx; die Bitanzahl kommt
 * einmalig ueber die FIFO.
 *
 * @param pio    PIO-Block.
 * @param sm     State-Machine.
 * @param offset Ladeadresse des Programms link_rx.
 * @param dim    Eingangsdimension (kanonischer Pinblock).
 */
static void init_rx(PIO pio, uint sm, uint offset, uint dim)
{
    const uint pin_data  = LINK_DATA(dim);
    const uint pin_ready = LINK_READY(dim);

    pio_sm_config config =
        link_rx_program_get_default_config(offset);

    /*
     * IN-Basis = DATA. Damit trifft "wait 1 pin 1" das STROBE und
     * "wait 1 pin 2" das SELECT dieses Links.
     */
    sm_config_set_in_pins(&config, pin_data);

    /* Side-Set = eigenes READY. */
    sm_config_set_sideset_pins(&config, pin_ready);

    /*
     * Shift-right ueber die volle Paketlaenge: das erste empfangene
     * Bit landet auf Position 0, es ist nichts zurechtzuruecken.
     */
    sm_config_set_in_shift(&config, true, false, 32);

    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    pio_gpio_init(pio, pin_ready);

    pio_sm_set_consecutive_pindirs(pio, sm, pin_data, 3, false);
    pio_sm_set_consecutive_pindirs(pio, sm, pin_ready, 1, true);

    /*
     * Pulldown auf den Eingaengen: eine unbeschaltete Leitung liest
     * als 0. Fuer SELECT heisst das "keine Anforderung", fuer
     * STROBE "kein Bit" -- die sicheren Ruhezustaende.
     */
    for (uint i = 0; i < 3; ++i) {
        gpio_set_pulls(pin_data + i, false, true);
    }

    pio_sm_set_pins_with_mask(pio, sm, 0, 1u << pin_ready);

    pio_sm_init(pio, sm, offset, &config);
    pio_sm_set_enabled(pio, sm, true);

    /* Bitanzahl setzen; das Programm liest sie einmalig nach Y. */
    pio_sm_put_blocking(pio, sm, LINK_BITS - 1);
}

void senke_init(void)
{
    senke_offset = pio_add_program(SENKE_PIO, &link_rx_program);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        init_rx(SENKE_PIO, d, senke_offset, d);
    }
}

void senke_rearm(void)
{
    PIO pio = SENKE_PIO;
    const uint offset = senke_offset;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, false);
        pio_sm_clear_fifos(pio, d);
        pio_sm_restart(pio, d);
        pio_sm_set_pins_with_mask(pio, d, 0, 1u << LINK_READY(d));
        pio_sm_exec(pio, d, pio_encode_jmp(offset));

        /*
         * Die Bitanzahl liest das Programm einmalig beim Start
         * nach Y. Nach dem Ruecksprung an den Anfang muss sie also
         * wieder in der FIFO liegen.
         */
        pio_sm_put(pio, d, LINK_BITS - 1u);
    }

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, true);
    }
}
