#ifndef KNOTEN_H
#define KNOTEN_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"

#include "packet.h"

/*
 * Hardware eines Transitknotens: Eingangsstufen und Einspeiser in
 * PIO0, Router in PIO1. Die Testmodi (modus_*.c) sprechen nur ueber
 * diese Schnittstelle mit der Hardware.
 */

#ifndef NODE_ADDRESS
#define NODE_ADDRESS 0x3    /* 0011: Eingaenge D0,D1 -- Ausgaenge D2,D3 */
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

/* Aus der Adresse abgeleitet (knoten_topologie). */
extern uint input_dim[CUBE_DIMENSIONS];
extern uint output_dim[CUBE_DIMENSIONS];
extern uint input_count;
extern uint output_count;

/* Ein- und Ausgaenge aus der Adresse ableiten. */
void knoten_topologie(void);

/* Router, Eingangsstufen und Einspeiser laden und starten. */
void knoten_init(void);

/* Alles neu aufsetzen (Slotanfang). */
void knoten_rearm(void);

/* Programmzaehler aller State-Machines in einem Wort (Diagnose). */
uint32_t knoten_pcs(void);

/*
 * Ein lokal zugestelltes Paket abholen. Der Router baut sein Wort
 * per Shift-left auf; hier kommt es in Leserichtung an, die Nutzlast
 * also in den unteren Bits.
 */
static inline bool knoten_empfangen(uint32_t *wort)
{
    if (pio_sm_is_rx_fifo_empty(pio1, 0)) {
        return false;
    }
    *wort = reverse32(pio_sm_get(pio1, 0));
    return true;
}

/* Einspeisen ueber die SM hinter den Eingangsstufen. */
static inline bool knoten_einspeisen_voll(void)
{
    return pio_sm_is_tx_fifo_full(pio0, input_count);
}

static inline void knoten_einspeisen(uint32_t wort)
{
    pio_sm_put(pio0, input_count, wort);
}

/* Der gewaehlte Testmodus; kehrt nie zurueck. */
void modus_lauf(void);

#endif /* KNOTEN_H */
