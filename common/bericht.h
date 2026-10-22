#ifndef BERICHT_H
#define BERICHT_H

#include <stdint.h>

#include "pico/stdlib.h"
#include "pico/stdio_usb.h"
#include "hardware/sync.h"

/*
 * ============================================================
 * Kern 0 misst, Kern 1 schreibt
 * ============================================================
 *
 * Kern 0 fasst stdio NICHT an -- weder printf noch getchar. Beide
 * nehmen im SDK Schloesser, und ein Kern, der in seiner Schleife auf
 * ein Schloss laeuft, verliert genau das, was er gerade misst. Eine
 * Debug-Ausgabe auf Kern 0 liess frueher die RX-FIFO volllaufen, der
 * Router blieb am PUSH haengen, und die Flusskontrolle schob die
 * Bremse durch den halben Wuerfel.
 *
 * Deshalb legt Kern 0 am Slotende seinen Bericht als Struct ab und
 * zaehlt eine Nummer hoch; Kern 1 sieht die neue Nummer, kopiert den
 * Bericht und gibt ihn aus. Ein Schloss braucht es nicht: Der naechste
 * Bericht kommt erst zwei Sekunden spaeter, Kern 1 ist laengst fertig.
 * Die Speicherbarriere sorgt dafuer, dass der Bericht vollstaendig
 * geschrieben ist, bevor die Nummer sich aendert -- und dass Kern 1
 * ihn erst danach liest.
 */

/* Kern 0: Bericht ablegen und freigeben. */
#define BERICHT_ABLEGEN(ablage, nummer, wert) \
    do {                                      \
        (ablage) = (wert);                    \
        __dmb();                              \
        (nummer)++;                           \
    } while (0)

/* Kern 1: liegt ein neuer Bericht vor? Merkt sich die Nummer. */
#define BERICHT_NEU(nummer, gesehen) \
    ((nummer) != (gesehen) ? (__dmb(), (gesehen) = (nummer), true) : false)

/*
 * Kurz auf eine USB-Konsole warten, damit die Startmeldungen nicht
 * ins Leere gehen -- aber nie lange: Nach einem Wuerfel-Reset muessen
 * die Knoten zuerst bereit sein, und ein Knoten, der Sekunden auf
 * eine Konsole wartet, die nie kommt, verpasst die ersten Slots.
 */
static inline void konsole_warten(uint32_t max_ms)
{
    const absolute_time_t deadline = make_timeout_time_ms(max_ms);

    while (!stdio_usb_connected() &&
           absolute_time_diff_us(get_absolute_time(), deadline) > 0) {
        sleep_ms(50);
    }

    sleep_ms(600);
}

#endif /* BERICHT_H */
