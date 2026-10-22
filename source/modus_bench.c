#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "bench.h"
#include "bericht.h"
#include "quelle.h"

/**
 * @file source/modus_bench.c
 * @brief Einzelpfad-Benchmark, Quellseite: sendet die Pfade, die in 0000 beginnen.
 *
 * ============================================================
 * Einzelpfad-Benchmark -- Quellseite
 * ============================================================
 *
 * Die Quelle ist Sender in 64 der 152 Slots: alle Pfade, die in
 * 0000 beginnen. In den uebrigen 88 schweigt sie.
 *
 * Sie hat zusaetzlich eine Aufgabe, die sonst niemand uebernehmen
 * kann: Sie gibt den Zeitnullpunkt. Mit dem Loslassen der
 * RUN-Leitung starten die Uhren aller fuenfzehn Knoten, und ab da
 * rechnet jeder denselben Zeitplan aus -- ohne Steuerkanal.
 */

/**
 * @brief Slotbericht der Quelle, von Kern 0 an Kern 1.
 */
typedef struct {
    uint16_t slot;                /**< Slot im Durchlauf */
    uint16_t pass;                /**< Durchlauf seit dem Reset */
    uint32_t sent;                /**< gesendete Pakete */
    uint32_t full;      /**< wie oft die Sende-FIFO voll war */
    uint32_t loops;     /**< Durchlaeufe der Sendeschleife */
} bericht_t;

static bericht_t         bericht;     /**< Ablage des letzten Slotberichts */
static volatile uint32_t bericht_nr;  /**< Nummer des letzten Berichts */

/**
 * @brief Kern 1: Slotberichte ausgeben, Neustartmarken setzen, Konsole lesen.
 */
static void kern1(void)
{
    uint32_t gesehen = 0;
    uint32_t berichte = 0;
    uint32_t resets  = 0;

    while (true) {
        if (quelle_resets() != resets) {
            resets = quelle_resets();
            berichte = 0;
            printf("=== Einzelpfad-Benchmark neu gestartet "
                   "(Reset %lu) ===\n", (unsigned long) resets);
        }

        if (BERICHT_NEU(bericht_nr, gesehen)) {
            version_melden(&berichte, "0000");

            const bericht_t b = bericht;
            bench_path_t p;
            char weg[32], von[8], nach[8];

            bench_path_at(b.slot, &p);
            bench_path_str(&p, weg);
            addr_str(p.start, von);
            addr_str(p.target, nach);

            printf("BENCHTX slot=%u durchlauf=%u von=%s nach=%s "
                   "weg=%s hops=%u gesendet=%lu stau=%lu takte=%lu\n",
                   (unsigned) b.slot, (unsigned) b.pass,
                   von, nach, weg, (unsigned) p.hops,
                   (unsigned long) b.sent,
                   (unsigned long) b.full,
                   (unsigned long) b.loops);
        }

        quelle_konsole();
        tight_loop_contents();
    }
}

void modus_lauf(void)
{
    bench_path_t path = { 0 };
    slot_pos_t   now;
    slot_win_t   win;
    bericht_t    st = { 0 };

    bool    is_tx = false;
    uint    dim   = 0;
    int32_t cur   = -2;

    printf("\n");
    printf("=== Einzelpfad-Benchmark ===\n");
    printf("%u Pfade (Selbstpruefung %u): 24 Wege Quelle->Senke "
           "und jede Knoten-zu-Knoten-Strecke.\n",
           (unsigned) BENCH_PATHS, bench_count());
    printf("Slot %u ms = %u ms Neuaufsetzen + %u ms senden + "
           "%u ms Ruhe.  Ein Durchlauf: %u s.\n",
           (unsigned) SLOT_MS, (unsigned) SLOT_START_MS,
           (unsigned) SLOT_SEND_MS, (unsigned) SLOT_GUARD_MS,
           (unsigned) (BENCH_PATHS * SLOT_MS / 1000u));
    printf("Vorlauf nach dem Reset: %u ms. Kennung = Adresse des "
           "Senders.\n", (unsigned) SLOT_EPOCH_MS);
    printf("'r' setzt den Wuerfel zurueck und beginnt von vorn.\n");

    uint64_t t0 = quelle_reset();
    slot_window(t0, -1, &win);

    multicore_launch_core1(kern1);

    while (true) {
        const uint64_t t = time_us_64();

        if (t >= win.end || quelle_reset_angefordert) {
            if (quelle_reset_abholen()) {
                t0  = quelle_reset();
                cur = -2;
            }

            /* Ergebnis des abgelaufenen Slots veroeffentlichen. */
            if (cur >= 0 && is_tx) {
                BERICHT_ABLEGEN(bericht, bericht_nr, st);
            }

            slot_pos(time_us_64() - t0, BENCH_PATHS, &now);

            quelle_rearm();

            cur = now.global;
            st  = (bericht_t) { .slot = now.slot, .pass = now.pass };

            is_tx = (now.global >= 0) &&
                    bench_path_at(now.slot, &path) &&
                    (path.start == SOURCE_ADDRESS);

            dim = is_tx ? path.dim[0] : 0u;

            slot_window(t0, now.global, &win);
            continue;
        }

        if (!is_tx || !slot_sending(&win, t)) {
            continue;
        }

        st.loops++;

        /*
         * Ist kein Platz frei, ist der LINK der Engpass -- genau das
         * soll er sein. Bleibt stau bei null, hat stattdessen die CPU
         * nicht nachgeliefert, und die gemessene Rate ist nicht die
         * des Netzes. Deshalb steht der Wert im Bericht.
         */
        if (!quelle_link_frei(dim)) {
            st.full++;
            continue;
        }

        quelle_senden(dim, bench_build(&path,
                                       bench_payload(SOURCE_ADDRESS,
                                                     st.sent)));
        st.sent++;
    }
}
