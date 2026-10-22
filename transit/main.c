#include <stdio.h>

#include "pico/stdlib.h"

#include "packet.h"
#include "bericht.h"
#include "knoten.h"

/**
 * @file transit/main.c
 * @brief Transitknoten: Start und Auswahl des Testmodus.
 *
 *
 * Welcher Modus laeuft, legt CMake fest, indem es genau eine der
 * Dateien modus_*.c dazubindet (siehe cube_firmware() in
 * CMakeLists.txt).
 */

/**
 * @brief Einstieg der Transitknoten: Konsole, Hardware, dann der Testmodus.
 *
 * @return Kehrt nie zurueck (modus_lauf() laeuft endlos).
 */
int main(void)
{
    stdio_init_all();

    knoten_topologie();

    /*
     * Nur kurz warten: Nach einem Wuerfel-Reset muessen die Knoten
     * zuerst bereit sein, Slot 0 beginnt wenige Sekunden spaeter.
     */
    konsole_warten(1500);

    printf("\n");
    printf("PIO cube transit (Knoten %u%u%u%u)\n",
           (NODE_ADDRESS >> 3) & 1u, (NODE_ADDRESS >> 2) & 1u,
           (NODE_ADDRESS >> 1) & 1u, NODE_ADDRESS & 1u);
    printf("=============================\n");
    printf("%u Eingaenge, %u Ausgaenge, Paket %u Bit\n",
           input_count, output_count, (unsigned) LINK_BITS);

    printf("Token dieses Knotens:\n");
    for (uint t = 0; t < output_count; ++t) {
        printf("  %u -> D%u  (SELECT=%u, READY=%u)\n",
               t, output_dim[t],
               PIN_SEL_BASE + t, LINK_READY(output_dim[t]));
    }
    printf("  %u -> LOCAL\n", output_count);

    printf("Eingaenge:\n");
    for (uint i = 0; i < input_count; ++i) {
        const uint d = input_dim[i];
        printf("  D%u: DATA=%2u STROBE=%2u SELECT=%2u READY=%2u\n",
               d, LINK_DATA(d), LINK_STROBE(d),
               LINK_SELECT(d), LINK_READY(d));
    }
    printf("Ausgang gemeinsam: DATA=%u STROBE=%u\n",
           PIN_OUT_DATA, PIN_OUT_STROBE);

    knoten_init();

    printf("Bereit.\n");

    modus_lauf();
}
