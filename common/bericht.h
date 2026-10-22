#ifndef BERICHT_H
#define BERICHT_H

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/stdio_usb.h"
#include "hardware/sync.h"

/**
 * @file bericht.h
 * @brief Uebergabe der Slotberichte an Kern 1 und Warten auf die Konsole.
 *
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

/**
 * @brief Kern 0: Bericht ablegen und fuer Kern 1 freigeben.
 *
 * @param ablage Gemeinsames Bericht-Struct (nicht volatile).
 * @param nummer Zaehler (volatile uint32_t), wird erhoeht.
 * @param wert   Der fertige Bericht dieses Slots.
 */
#define BERICHT_ABLEGEN(ablage, nummer, wert) \
    do {                                      \
        (ablage) = (wert);                    \
        __dmb();                              \
        (nummer)++;                           \
    } while (0)

/**
 * @brief Kern 1: Liegt ein neuer Bericht vor?
 *
 * Merkt sich die Nummer, damit jeder Bericht genau einmal ausgegeben
 * wird. Danach darf die Ablage gelesen werden.
 *
 * @param nummer  Zaehler aus BERICHT_ABLEGEN().
 * @param gesehen Zuletzt gesehene Nummer (lokal auf Kern 1).
 * @return true, wenn seit dem letzten Aufruf ein Bericht dazukam.
 */
#define BERICHT_NEU(nummer, gesehen) \
    ((nummer) != (gesehen) ? (__dmb(), (gesehen) = (nummer), true) : false)

/**
 * @brief Kurz auf eine USB-Konsole warten.
 *
 * Damit gehen die Startmeldungen nicht ins Leere -- aber nie lange:
 * Nach einem Wuerfel-Reset muessen die Knoten zuerst bereit sein, und
 * ein Knoten, der Sekunden auf eine Konsole wartet, die nie kommt,
 * verpasst die ersten Slots.
 *
 * @param max_ms Hoechstens so lange warten; danach noch 600 ms Ruhe.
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

#ifndef CUBE_COMMIT
#define CUBE_COMMIT "unbekannt"       /**< Commit, aus dem gebaut wurde (setzt CMake) */
#endif
#ifndef CUBE_BUILD_INFO
#define CUBE_BUILD_INFO ""            /**< Testmodus-Optionen des Builds (setzt CMake) */
#endif

/** Die Versionszeile kommt mit dem ersten und dann jedem so-vielten Bericht. */
#define VERSION_ALLE_BERICHTE 32u

/**
 * @brief Kern 1: Versionszeile ausgeben, regelmaessig zwischen den Berichten.
 *
 * Gerufen vor jedem Slotbericht. Geschrieben wird beim ersten Bericht
 * nach dem Start bzw. Reset und danach bei jedem
 * ::VERSION_ALLE_BERICHTE-ten. Die erste Zeile steht damit hinter dem
 * Reset im Protokoll -- eine Startmeldung wuerde tools/bench mit dem
 * Vorlauf verwerfen --, und die Wiederholung ersetzt eine Zeile, die
 * beim Neuverbinden eines USB-Anschlusses verloren ging. Die Quelle, die
 * beim Wuerfel-Reset nicht neu startet, setzt *zaehler nach jedem Reset
 * auf 0.
 *
 * Format: "VERSION knoten=0110 commit=1ea0af9 modus=workload ..."
 *
 * @param zaehler Berichtszaehler des Aufrufers.
 * @param knoten  Adresse dieses Boards als Text.
 */
static inline void version_melden(uint32_t *zaehler, const char *knoten)
{
    if (*zaehler % VERSION_ALLE_BERICHTE == 0u) {
        printf("VERSION knoten=%s commit=%s %s\n",
               knoten, CUBE_COMMIT, CUBE_BUILD_INFO);
    }
    (*zaehler)++;
}

#endif /* BERICHT_H */
