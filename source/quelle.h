#ifndef QUELLE_H
#define QUELLE_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/*
 * Hardware der Quelle: vier Sende-SMs und die RUN-Leitung.
 *
 * Die Testmodi (modus_*.c) sprechen nur ueber diese Schnittstelle mit
 * der Hardware. SM-Nummer = Dimension des Links.
 */

#define QUELLE_PIO       pio0
#define PIN_CUBE_RESET   22u

/* Sende-SMs laden und starten, RUN-Leitung loslassen. */
void quelle_init(void);

/* Alle vier Sende-SMs neu aufsetzen (Slotanfang). */
void quelle_rearm(void);

/*
 * Wuerfel ueber die RUN-Leitung zuruecksetzen. Liefert den Nullpunkt
 * der Knotenuhren in der Zeitrechnung der Quelle.
 */
uint64_t quelle_reset(void);

/* Wie oft quelle_reset() lief -- fuer die Neustartmarke im Protokoll. */
uint32_t quelle_resets(void);

/* Kern 1: Konsole lesen; ein 'r' fordert einen Wuerfel-Reset an. */
void quelle_konsole(void);

/* Kern 0: Liegt eine Reset-Anforderung vor? Nimmt sie dabei ab. */
extern volatile bool quelle_reset_angefordert;

static inline bool quelle_reset_abholen(void)
{
    if (!quelle_reset_angefordert) {
        return false;
    }
    quelle_reset_angefordert = false;
    return true;
}

/* Hat der Link Platz fuer ein Paket? Es braucht zwei FIFO-Plaetze. */
static inline bool quelle_link_frei(uint dim)
{
    return pio_sm_get_tx_fifo_level(QUELLE_PIO, dim) <= 2u;
}

/*
 * Ein Paket senden. wort traegt alle Tokenslots ab T0; die Quelle
 * verbraucht T0 selbst -- sie hat den Link ja schon gewaehlt -- und
 * schiebt den Rest hinaus. Die beiden Fuellbits entstehen dabei von
 * selbst, weil oben Nullen nachruecken.
 */
static inline void quelle_senden(uint dim, uint32_t wort)
{
    pio_sm_put(QUELLE_PIO, dim, LINK_BITS - 1u);
    pio_sm_put(QUELLE_PIO, dim, wort >> TOKEN_BITS);
}

/* Der gewaehlte Testmodus; kehrt nie zurueck. */
void modus_lauf(void);

#endif /* QUELLE_H */
