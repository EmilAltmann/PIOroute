#include <stdio.h>

#include "pico/stdlib.h"

#include "packet.h"
#include "bericht.h"
#include "senke.h"

/**
 * @file sink/main.c
 * @brief Senke, Adresse 1111: Start und Auswahl des Testmodus.
 *
 *
 * Welcher Modus laeuft, legt CMake fest, indem es genau eine der
 * Dateien modus_*.c dazubindet (siehe cube_firmware() in
 * CMakeLists.txt).
 */

/**
 * @brief Einstieg der Senke: Konsole, Hardware, dann der Testmodus.
 *
 * @return Kehrt nie zurueck (modus_lauf() laeuft endlos).
 */
int main(void)
{
    stdio_init_all();

    /* Kurz: Slot 0 beginnt wenige Sekunden nach dem Reset. */
    konsole_warten(1200);

    printf("\n");
    printf("PIO cube sink (Knoten 1111)\n");
    printf("===========================\n");
    printf("Vier Eingaenge, kein Ausgang, keine Arbitrierung.\n");

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        printf("  D%u: DATA=%2u STROBE=%2u SELECT=%2u READY=%2u\n",
               d, LINK_DATA(d), LINK_STROBE(d),
               LINK_SELECT(d), LINK_READY(d));
    }

    senke_init();

    printf("Bereit.\n");

    modus_lauf();
}
