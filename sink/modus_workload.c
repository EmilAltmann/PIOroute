#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "bericht.h"
#include "senke.h"

/**
 * @file sink/modus_workload.c
 * @brief Lastbetrieb, Senke: sammelt die Antworten aller vierzehn Knoten.
 *
 * ============================================================
 * Lastbetrieb -- Senke als Sammler
 * ============================================================
 *
 * Nimmt die Antworten aller vierzehn Knoten entgegen, gemischt auf
 * allen vier Eingaengen. Die Kennung sagt, von wem eine Antwort
 * stammt; die Nummer ist die der urspruenglichen Anfrage. Je
 * Antwortendem muss die Folge bei null beginnen und lueckenlos
 * sein -- dann ist jede Anfrage dorthin auch angekommen und
 * beantwortet worden.
 */

/**
 * @brief Slotbericht der Senke, von Kern 0 an Kern 1.
 */
typedef struct {
    uint16_t slot;                /**< Slot im Durchlauf */
    uint16_t pass;                /**< Durchlauf seit dem Reset */
    uint32_t count[16];                 /**< Antworten je Knoten */
    uint32_t gaps[16];            /**< Folgeluecken je Eintrag */
    int32_t  first[16];           /**< erste gesehene Nummer je Eintrag, -1 = keine */
    uint32_t input[CUBE_DIMENSIONS];    /**< Ankuenfte je Eingang */
    uint32_t stray;               /**< fremd zugestellte Pakete */
    uint32_t stray_req;           /**< Ziele fremd zugestellter Anfragen als Bitmaske */
    int32_t  first_err;           /**< us ab Slotbeginn bis zum ersten Fehler, -1 = keiner */
} bericht_t;

static bericht_t         bericht;     /**< Ablage des letzten Slotberichts */
static volatile uint32_t bericht_nr;  /**< Nummer des letzten Berichts */

/**
 * @brief Kern 1: Slotberichte ausgeben.
 */
static void kern1(void)
{
    uint32_t gesehen = 0;
    uint32_t berichte = 0;

    while (true) {
        if (BERICHT_NEU(bericht_nr, gesehen)) {
            version_melden(&berichte, "1111");

            const bericht_t b = bericht;
            uint32_t sum = 0;

            for (uint x = 1; x < 15u; ++x) {
                sum += b.count[x];
            }

            printf("WLRX slot=%u durchlauf=%u route=%s angebot=%lu "
                   "summe=%lu fremd=%lu eingaenge=%lu,%lu,%lu,%lu",
                   (unsigned) b.slot, (unsigned) b.pass,
                   wl_strategy_name(wl_strategy(b.slot)),
                   (unsigned long) wl_rate[wl_level(b.slot)],
                   (unsigned long) sum,
                   (unsigned long) b.stray,
                   (unsigned long) b.input[0],
                   (unsigned long) b.input[1],
                   (unsigned long) b.input[2],
                   (unsigned long) b.input[3]);

            printf(" antworten=");
            for (uint x = 1; x < 15u; ++x) {
                printf("%s%lu", x > 1u ? "," : "",
                       (unsigned long) b.count[x]);
            }
            printf(" luecken=");
            for (uint x = 1; x < 15u; ++x) {
                printf("%s%lu", x > 1u ? "," : "",
                       (unsigned long) b.gaps[x]);
            }
            printf(" fremde_ziele=%04lx erster_fehler_us=%ld",
                   (unsigned long) b.stray_req,
                   (long) b.first_err);
            printf(" erste=");
            for (uint x = 1; x < 15u; ++x) {
                printf("%s%ld", x > 1u ? "," : "",
                       (long) b.first[x]);
            }
            printf("\n");
        }

        tight_loop_contents();
    }
}

void modus_lauf(void)
{
    /* Zaehler des laufenden Slots; am Slotende wird daraus der Bericht. */
    bericht_t  st;
    uint32_t   last[16];
    slot_pos_t now = { -1, 0, 0 };
    slot_win_t win = { 0, 0, 0, 0 };
    int32_t    cur = -2;

    st = (bericht_t) { .first_err = -1 };
    for (uint x = 0; x < 16u; ++x) {
        st.first[x] = -1;
        last[x] = 0;
    }

    printf("Lastbetrieb: %u Slots, Sammler fuer 14 Knoten.\n",
           (unsigned) WL_SLOTS);

    multicore_launch_core1(kern1);

    while (true) {
        const uint64_t t = time_us_64();
        const bool boundary = (t >= win.end);

        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            uint32_t value;

            while (senke_empfangen(d, &value)) {
                /*
                 * Kompakte Pakete: Die Nutzlast liegt bei JEDEM
                 * Absender bei Bit 0, unabhaengig von seiner
                 * Entfernung.
                 */
                const uint32_t payload =
                    value & ((1u << PAYLOAD_BITS) - 1u);

                const uint x = (payload >> 20) & 0xfu;

                if (cur < 0 || x == 0u || x == 15u ||
                    (payload & WL_KIND_REQ)) {
                    st.stray++;
                    if (payload & WL_KIND_REQ) {
                        st.stray_req |= 1u << x;
                    }
                    if (st.first_err < 0) {
                        st.first_err = (int32_t) ((uint32_t) t - win.begin32);
                    }
                    continue;
                }

                const uint32_t seq = payload & WL_SEQ_MASK;

                if (st.first[x] < 0) {
                    st.first[x] = (int32_t) seq;
                } else if (seq != ((last[x] + 1u) & WL_SEQ_MASK)) {
                    st.gaps[x]++;
                    if (st.first_err < 0) {
                        st.first_err = (int32_t) ((uint32_t) t - win.begin32);
                    }
                }

                last[x] = seq;
                st.count[x]++;
                st.input[d]++;
            }
        }

        if (!boundary) {
            continue;
        }

        if (cur >= 0) {
            st.slot = now.slot;
            st.pass = now.pass;
            BERICHT_ABLEGEN(bericht, bericht_nr, st);
        }

        slot_pos(t, WL_SLOTS, &now);

        senke_rearm();

        cur = now.global;

        st = (bericht_t) { .first_err = -1 };
        for (uint x = 0; x < 16u; ++x) {
            st.first[x] = -1;
            last[x] = 0;
        }

        slot_window(0, now.global, &win);
    }
}
