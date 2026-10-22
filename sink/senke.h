#ifndef SENKE_H
#define SENKE_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/*
 * Hardware der Senke: vier Empfangs-SMs, je Eingang eine, SM-Nummer
 * = Dimension. Die Testmodi (modus_*.c) sprechen nur ueber diese
 * Schnittstelle mit der Hardware.
 */

#define SENKE_PIO pio0

/* Empfangs-SMs laden und starten. */
void senke_init(void);

/* Alle vier Empfangs-SMs neu aufsetzen (Slotanfang). */
void senke_rearm(void);

/*
 * Ein Paket vom Eingang dim abholen, falls eines da ist. Die Senke
 * schiebt nach rechts, das Wort kommt in Leserichtung an.
 */
static inline bool senke_empfangen(uint dim, uint32_t *wort)
{
    if (pio_sm_is_rx_fifo_empty(SENKE_PIO, dim)) {
        return false;
    }
    *wort = pio_sm_get(SENKE_PIO, dim);
    return true;
}

/* Der gewaehlte Testmodus; kehrt nie zurueck. */
void modus_lauf(void);

#endif /* SENKE_H */
