#ifndef QUELLE_H
#define QUELLE_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/**
 * @file quelle.h
 * @brief Hardware-Schicht der Quelle: vier Sende-SMs und die RUN-Leitung.
 *
 * Die Testmodi (modus_*.c) sprechen nur ueber diese Schnittstelle mit
 * der Hardware. SM-Nummer = Dimension des Links.
 */

#define QUELLE_PIO       pio0         /**< PIO-Block der Sende-SMs */
#define PIN_CUBE_RESET   22u          /**< GPIO der RUN-Leitung (Open Drain) */

/**
 * @brief Sende-SMs laden und starten, RUN-Leitung loslassen.
 */
void quelle_init(void);

/**
 * @brief Alle vier Sende-SMs neu aufsetzen (Slotanfang).
 *
 * Laeuft in der Ruhephase am Slotanfang, wenn im ganzen Netz nichts
 * unterwegs ist. Genau deshalb ist es gefahrlos.
 */
void quelle_rearm(void);

/**
 * @brief Wuerfel ueber die RUN-Leitung zuruecksetzen.
 *
 * Legt die Sende-SMs still, zieht RUN fuer RESET_PULSE_MS, laesst los
 * und setzt die Sende-SMs neu auf.
 *
 * @return Nullpunkt der Knotenuhren in der Zeitrechnung der Quelle
 *         (time_us_64() beim Loslassen).
 */
uint64_t quelle_reset(void);

/**
 * @brief Wie oft quelle_reset() lief.
 *
 * @return Anzahl der Resets seit dem Start -- fuer die Neustartmarke
 *         im Protokoll.
 */
uint32_t quelle_resets(void);

/**
 * @brief Kern 1: Konsole lesen; ein 'r' fordert einen Wuerfel-Reset an.
 */
void quelle_konsole(void);

/** Von Kern 1 gesetzt, wenn ueber die Konsole ein Reset angefordert wurde. */
extern volatile bool quelle_reset_angefordert;

/**
 * @brief Kern 0: Liegt eine Reset-Anforderung vor? Nimmt sie dabei ab.
 *
 * @return true genau einmal je Anforderung.
 */
static inline bool quelle_reset_abholen(void)
{
    if (!quelle_reset_angefordert) {
        return false;
    }
    quelle_reset_angefordert = false;
    return true;
}

/**
 * @brief Hat ein Link Platz fuer ein Paket?
 *
 * Ein Paket braucht zwei FIFO-Plaetze (Bitanzahl und Datenwort).
 *
 * @param dim Dimension des Links = SM-Nummer.
 * @return true, wenn hoechstens zwei der vier Plaetze belegt sind.
 */
static inline bool quelle_link_frei(uint dim)
{
    return pio_sm_get_tx_fifo_level(QUELLE_PIO, dim) <= 2u;
}

/**
 * @brief Ein Paket senden.
 *
 * Die Quelle verbraucht T0 selbst -- sie hat den Link ja schon
 * gewaehlt -- und schiebt den Rest hinaus. Die beiden Fuellbits
 * entstehen dabei von selbst, weil oben Nullen nachruecken.
 *
 * @param dim  Dimension des Links = SM-Nummer; vorher quelle_link_frei().
 * @param wort Paketwort mit allen Tokenslots ab T0.
 */
static inline void quelle_senden(uint dim, uint32_t wort)
{
    pio_sm_put(QUELLE_PIO, dim, LINK_BITS - 1u);
    pio_sm_put(QUELLE_PIO, dim, wort >> TOKEN_BITS);
}

/**
 * @brief Der gewaehlte Testmodus (modus_*.c); kehrt nie zurueck.
 */
void modus_lauf(void);

#endif /* QUELLE_H */
