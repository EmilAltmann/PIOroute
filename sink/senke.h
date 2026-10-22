#ifndef SENKE_H
#define SENKE_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/**
 * @file senke.h
 * @brief Hardware-Schicht der Senke: vier Empfangs-SMs.
 *
 * Hardware der Senke: vier Empfangs-SMs, je Eingang eine, SM-Nummer
 * = Dimension. Die Testmodi (modus_*.c) sprechen nur ueber diese
 * Schnittstelle mit der Hardware.
 */

#define SENKE_PIO pio0                /**< PIO-Block der Empfangs-SMs */

/**
 * @brief Empfangs-SMs laden und starten.
 */
void senke_init(void);

/**
 * @brief Alle vier Empfangs-SMs neu aufsetzen (Slotanfang).
 *
 * Legt dabei die Bitanzahl wieder in die FIFO, weil das Programm sie
 * nur einmal beim Start liest.
 */
void senke_rearm(void);

/**
 * @brief Ein Paket von einem Eingang abholen, falls eines da ist.
 *
 * Die Senke schiebt nach rechts, das Wort kommt in Leserichtung an.
 *
 * @param dim  Eingangsdimension = SM-Nummer.
 * @param wort Ziel.
 * @return false, wenn die FIFO dieses Eingangs leer ist.
 */
static inline bool senke_empfangen(uint dim, uint32_t *wort)
{
    if (pio_sm_is_rx_fifo_empty(SENKE_PIO, dim)) {
        return false;
    }
    *wort = pio_sm_get(SENKE_PIO, dim);
    return true;
}

/**
 * @brief Der gewaehlte Testmodus (modus_*.c); kehrt nie zurueck.
 */
void modus_lauf(void);

#endif /* SENKE_H */
