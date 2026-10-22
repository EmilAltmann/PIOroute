#include <stdio.h>

#include "pico/stdlib.h"

#include "packet.h"
#include "bericht.h"
#include "quelle.h"

/**
 * @file source/main.c
 * @brief Quelle, Adresse 0000: Start und Auswahl des Testmodus.
 *
 *
 * Welcher Modus laeuft, legt CMake fest, indem es genau eine der
 * Dateien modus_*.c dazubindet (siehe cube_firmware() in
 * CMakeLists.txt).
 */

/**
 * @brief Einstieg der Quelle: Konsole, Hardware, dann der Testmodus.
 *
 * @return Kehrt nie zurueck (modus_lauf() laeuft endlos).
 */
int main(void)
{
    stdio_init_all();

    /*
     * Die Quelle darf laenger auf die Konsole warten als die Knoten:
     * Sie setzt den Wuerfel ohnehin erst danach zurueck.
     */
    konsole_warten(8000);

    printf("\n");
    printf("PIO cube source (Knoten 0000)\n");
    printf("=============================\n");
    printf("Vier Ausgaenge, kein Eingang, keine Arbitrierung.\n");
    printf("Sendet %u Bit je Paket (Token 0 wird hier verbraucht).\n",
           (unsigned) LINK_BITS);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        printf("  D%u: DATA=%2u STROBE=%2u SELECT=%2u READY=%2u\n",
               d, LINK_DATA(d), LINK_STROBE(d),
               LINK_SELECT(d), LINK_READY(d));
    }

    quelle_init();

    printf("Bereit. Wuerfel-Reset: 'r' auf der Konsole (RUN an GP%u).\n",
           (unsigned) PIN_CUBE_RESET);

    modus_lauf();
}
