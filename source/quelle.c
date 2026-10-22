#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "link_tx.pio.h"
#include "link_config.h"
#include "packet.h"
#include "quelle.h"

/**
 * @file quelle.c
 * @brief Hardware-Schicht der Quelle: Sende-SMs und RUN-Leitung.
 *
 * Quellknoten, Adresse 0000.
 *
 * Kein Eingang, vier Ausgaenge. Damit gibt es keine geteilte
 * Ressource -- und folglich auch keine Arbitrierung, keinen
 * Token-Ring und keinen internen Link. Der Knoten besteht schlicht
 * aus vier unabhaengigen Sende-State-Machines, die alle dasselbe
 * Programm ausfuehren und sich nur in ihren Pin-Basen
 * unterscheiden.
 *
 * Anders als eine Transitstufe teilt die Quelle DATA und STROBE
 * NICHT ueber ihre Ausgaenge. Der Grund ist Bequemlichkeit, nicht
 * Notwendigkeit: Ohne Teilung braucht es keine gemeinsame
 * Bitschleife und damit keine Instruktionsakrobatik. Aus Sicht des
 * Nachbarn sieht der Link identisch aus.
 *
 * Die CPU verbraucht das erste Routing-Token selbst -- sie
 * berechnet die Route ohnehin -- und schiebt den Rest in die FIFO
 * der gewaehlten State-Machine.
 */

/*
 * ============================================================
 * Wuerfel-Reset ueber eine geteilte RUN-Leitung
 * ============================================================
 *
 * Alle Knoten haengen mit RUN an einer Leitung, die dieser Pin
 * herunterzieht. Zwei Dinge sind dabei wichtig:
 *
 * OPEN DRAIN. Der Ausgangswert bleibt immer 0; geschaltet wird nur
 * die RICHTUNG. Als Eingang ist der Pin hochohmig und die internen
 * Pull-ups der Knoten ziehen RUN hoch. Wuerde die Quelle aktiv high
 * treiben, kaempfte sie gegen einen gleichzeitig gedrueckten
 * Taster -- und gegen fuenfzehn Boards, die gerade im Reset sind.
 *
 * DIE QUELLE HAENGT NICHT MIT DRAN. Sonst wuerde sie sich selbst
 * zuruecksetzen und die Leitung dabei sofort loslassen; der Impuls
 * waere nur Mikrosekunden lang. So haelt sie ihn kontrolliert und
 * setzt ihren eigenen Zustand danach in Software zurueck.
 */
#define RESET_PULSE_MS   20u          /**< Laenge des RUN-Impulses in ms */

static uint quelle_offset;            /**< Ladeadresse des Programms link_tx */

volatile bool quelle_reset_angefordert;

/**
 * Zaehlt die Resets. Kern 1 setzt daraufhin eine Marke ins
 * Protokoll -- und die braucht die Auswertung zwingend: Vor dem
 * Reset laufen die Uhren der Boards NICHT synchron, weil jedes
 * zuletzt zu einem anderen Zeitpunkt gestartet ist. Zeilen von
 * davor tragen deshalb Slotnummern, die nichts miteinander zu tun
 * haben. Die Knoten melden sich nach dem Reset ohnehin neu; nur
 * die Quelle startet nicht mit durch und braucht diese Marke.
 */
static volatile uint32_t reset_zaehler;

/**
 * @brief Eine Sende-SM fuer Dimension d einrichten und starten.
 *
 * Alle Aufrufe benutzen dasselbe Programm link_tx; alles
 * Linkspezifische steckt in den Pin-Basen.
 *
 * @param pio    PIO-Block.
 * @param sm     State-Machine.
 * @param offset Ladeadresse des Programms link_tx.
 * @param dim    Dimension des Links (kanonischer Pinblock).
 */
static void init_tx(PIO pio, uint sm, uint offset, uint dim)
{
    const uint pin_data   = LINK_DATA(dim);
    const uint pin_strobe = LINK_STROBE(dim);
    const uint pin_ready  = LINK_READY(dim);

    pio_sm_config config =
        link_tx_program_get_default_config(offset);

    sm_config_set_out_pins(&config, pin_data, 1);

    /* Side-Set = STROBE (Bit 0) und SELECT (Bit 1). */
    sm_config_set_sideset_pins(&config, pin_strobe);

    /* IN-Basis = eigenes READY, damit WAIT ... PIN 0 passt. */
    sm_config_set_in_pins(&config, pin_ready);

    sm_config_set_out_shift(&config, true, true, 32);
    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    /* DATA, STROBE und SELECT treiben wir. */
    pio_gpio_init(pio, pin_data);
    pio_gpio_init(pio, pin_strobe);
    pio_gpio_init(pio, LINK_SELECT(dim));

    pio_sm_set_consecutive_pindirs(pio, sm, pin_data, 3, true);
    pio_sm_set_consecutive_pindirs(pio, sm, pin_ready, 1, false);

    /* READY kommt vom Nachbarn; ohne Nachbar heisst das "nicht
     * bereit", nicht "floatend". */
    gpio_set_pulls(pin_ready, false, true);

    pio_sm_set_pins_with_mask(
        pio, sm, 0,
        (1u << pin_data) | (3u << pin_strobe)
    );

    pio_sm_init(pio, sm, offset, &config);
    pio_sm_set_enabled(pio, sm, true);
}

void quelle_init(void)
{
    quelle_offset = pio_add_program(QUELLE_PIO, &link_tx_program);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        init_tx(QUELLE_PIO, d, quelle_offset, d);
    }

    gpio_init(PIN_CUBE_RESET);
    gpio_put(PIN_CUBE_RESET, 0);              /* Wert steht fest auf low */
    gpio_set_dir(PIN_CUBE_RESET, GPIO_IN);    /* losgelassen */
}

/*
 * Die vier Sende-SMs neu aufsetzen.
 *
 * Laeuft in der Ruhephase am Slotanfang, wenn im ganzen Netz
 * nichts unterwegs ist. Genau deshalb ist es gefahrlos: Der
 * abgeschaltete Sende-Watchdog war gefaehrlich, WEIL er mitten im
 * Paket zuschlug.
 */
void quelle_rearm(void)
{
    PIO pio = QUELLE_PIO;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, false);
        pio_sm_clear_fifos(pio, d);
        pio_sm_restart(pio, d);

        pio_sm_set_pins_with_mask(
            pio, d, 0,
            (1u << LINK_DATA(d)) | (3u << LINK_STROBE(d))
        );

        pio_sm_exec(pio, d, pio_encode_jmp(quelle_offset));
    }

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, true);
    }
}

uint64_t quelle_reset(void)
{
    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(QUELLE_PIO, d, false);
        pio_sm_clear_fifos(QUELLE_PIO, d);
    }

    gpio_set_dir(PIN_CUBE_RESET, GPIO_OUT);
    sleep_ms(RESET_PULSE_MS);
    gpio_set_dir(PIN_CUBE_RESET, GPIO_IN);

    /*
     * Ab HIER zaehlt time_us_64() auf den Knoten -- allerdings erst,
     * wenn sie hochgefahren sind. Gemessen liegen sie dadurch rund
     * 33 ms hinter der Quelle, von Board zu Board um wenige ms
     * verschieden (DOKUMENTATION.md, 8.6).
     */
    const uint64_t t0 = time_us_64();

    quelle_rearm();

    reset_zaehler++;

    return t0;
}

uint32_t quelle_resets(void)
{
    return reset_zaehler;
}

void quelle_konsole(void)
{
    const int cmd = getchar_timeout_us(0);

    if (cmd == 'r' || cmd == 'R') {
        quelle_reset_angefordert = true;
    }
}
