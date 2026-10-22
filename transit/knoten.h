#ifndef KNOTEN_H
#define KNOTEN_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/**
 * @file knoten.h
 * @brief Hardware-Schicht eines Transitknotens.
 *
 * Hardware eines Transitknotens: Eingangsstufen und Einspeiser in
 * PIO0, Router in PIO1. Die Testmodi (modus_*.c) sprechen nur ueber
 * diese Schnittstelle mit der Hardware.
 */

#ifndef NODE_ADDRESS
#define NODE_ADDRESS 0x3              /**< Adresse dieses Knotens (setzt CMake je Image) */
#endif

enum {
    PIN_SEL_BASE    = 18,   /* SET-Gruppe, bis zu drei Ausgaenge */
    PIN_INT_DATA    = 21,
    PIN_INT_STROBE  = 22,
    PIN_INT_READY   = 26,   /* Side-Set-Bit 0 des Routers */
    PIN_OUT_STROBE  = 27,   /* Side-Set-Bit 1 des Routers */
    PIN_OUT_DATA    = 28,

    /*
     * Der gemeinsame Relay-Teil traegt Side-Set-Bits der
     * Eingangsstufe. Der Einspeiser muss dieselbe Side-Set-FORM
     * konfigurieren, sonst laese die State-Machine sie als Delay.
     *
     * Der Pin selbst ist bei ihm bedeutungslos -- die Pindir wird
     * nie auf Ausgang gesetzt, die Schreibzugriffe verpuffen also.
     * Er zeigt trotzdem bewusst auf die Onboard-LED: Die liegt
     * nicht am Stiftleisten-Rand und kann deshalb nie mit einer
     * Verdrahtung kollidieren. Frueher stand hier GP1 -- harmlos,
     * solange dort nichts lag, aber genau dort liegt jetzt der
     * UART zum Sammler.
     */
    PIN_INJECT_SIDESET = 25
};

extern uint input_dim[CUBE_DIMENSIONS];   /**< Eingangsdimensionen, aufsteigend */
extern uint output_dim[CUBE_DIMENSIONS];  /**< Ausgangsdimensionen, aufsteigend */
extern uint input_count;                  /**< Anzahl Eingaenge = Einspeise-SM */
extern uint output_count;                 /**< Anzahl Ausgaenge = LOCAL-Token */

/**
 * @brief Ein- und Ausgaenge aus der Adresse ableiten.
 *
 * Eingaenge sind die gesetzten Bits, Ausgaenge die nicht gesetzten.
 * Fuellt input_dim, output_dim, input_count und output_count.
 */
void knoten_topologie(void);

/**
 * @brief Router, Eingangsstufen und Einspeiser laden und starten.
 *
 * Setzt die Eingangspins auf Pulldown, laedt den Router mit gepatchter
 * Sprungtabelle in PIO1, die Eingangsstufen und Einspeiser in PIO0 und
 * gibt genau einen Token in den Ring. Vorher knoten_topologie().
 */
void knoten_init(void);

/**
 * @brief Alles neu aufsetzen (Slotanfang).
 *
 * Eingangsstufen, Einspeiser, Router und Arbitrierungs-Token. Gefahrlos,
 * weil am Slotanfang nichts unterwegs ist.
 */
void knoten_rearm(void);

/**
 * @brief Programmzaehler aller State-Machines in einem Wort (Diagnose).
 *
 * @return Bits 0..23: SM0..SM3 je 6 Bit (PC relativ zur Eingangsstufe,
 *         Einspeiser im eigenen Vorspann als 32 + PC), Bits 24..29:
 *         Router-PC.
 */
uint32_t knoten_pcs(void);

/**
 * @brief Ein lokal zugestelltes Paket abholen, falls eines da ist.
 *
 * Der Router baut sein Wort per Shift-left auf; hier kommt es in
 * Leserichtung an, die Nutzlast also in den unteren Bits.
 *
 * @param wort Ziel.
 * @return false, wenn die RX-FIFO des Routers leer ist.
 */
static inline bool knoten_empfangen(uint32_t *wort)
{
    if (pio_sm_is_rx_fifo_empty(pio1, 0)) {
        return false;
    }
    *wort = reverse32(pio_sm_get(pio1, 0));
    return true;
}

/**
 * @brief Ist die FIFO des Einspeisers voll?
 *
 * Eingespeist wird ueber die SM hinter den Eingangsstufen.
 *
 * @return true, wenn kein Paket mehr hineinpasst.
 */
static inline bool knoten_einspeisen_voll(void)
{
    return pio_sm_is_tx_fifo_full(pio0, input_count);
}

/**
 * @brief Ein Paket einspeisen.
 *
 * @param wort Paketwort mit allen Tokenslots ab dem eigenen; der
 *             eigene Router verbraucht das erste Token.
 */
static inline void knoten_einspeisen(uint32_t wort)
{
    pio_sm_put(pio0, input_count, wort);
}

/**
 * @brief Der gewaehlte Testmodus (modus_*.c); kehrt nie zurueck.
 */
void modus_lauf(void);

#endif /* KNOTEN_H */
