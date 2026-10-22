#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "nodetest.h"
#include "bericht.h"
#include "senke.h"

/**
 * @file sink/modus_nodetest.c
 * @brief Knotentest, Senke: Buchfuehrung je Strom und Ankunftseingang.
 *
 * ============================================================
 * Knotentest -- Senke
 * ============================================================
 *
 * Fuehrt je Strom Buch: weitergeleitet (Eingang x Ausgang des
 * Pruefling) und eingespeist (je Ausgang). Ein Strom darf nur auf
 * dem Senkeneingang ankommen, auf dem sein Abflussweg endet -- alles
 * andere ist Fehlleitung und wird als fremd gezaehlt.
 */

/**
 * @brief Slotbericht der Senke, von Kern 0 an Kern 1.
 */
typedef struct {
    uint16_t slot;                /**< Slot im Durchlauf */
    uint16_t pass;                /**< Durchlauf seit dem Reset */
    uint32_t count[NT_STREAMS];   /**< empfangene Pakete je Strom */
    uint32_t gaps[NT_STREAMS];    /**< Folgeluecken je Eintrag */
    int32_t  first[NT_STREAMS];   /**< erste gesehene Nummer je Eintrag, -1 = keine */
    uint64_t expect;                /**< Bitmaske der erwarteten Stroeme */
    uint32_t stray;               /**< fremd zugestellte Pakete */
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
            nt_cfg_t c;
            char dut[8], msk[8];

            nt_cfg_at(b.slot, &c);
            addr_str(c.dut, dut);
            addr_str(c.inmask, msk);

            printf("NTRX slot=%u durchlauf=%u dut=%s eingaenge=%s "
                   "lokal=%u einspeisen=%u fremd=%lu erster_fehler_us=%ld s=",
                   (unsigned) b.slot, (unsigned) b.pass,
                   dut, msk, (unsigned) c.local_pct, (unsigned) c.inject,
                   (unsigned long) b.stray, (long) b.first_err);

            bool first = true;

            for (uint i = 0; i < NT_STREAMS; ++i) {
                if (((b.expect >> i) & 1u) || b.count[i]) {
                    printf("%s%u:%lu:%lu:%ld", first ? "" : ",", i,
                           (unsigned long) b.count[i],
                           (unsigned long) b.gaps[i],
                           (long) b.first[i]);
                    first = false;
                }
            }
            printf("\n");
        }

        tight_loop_contents();
    }
}

void modus_lauf(void)
{
    const uint total = nt_slots();

    /* Zaehler des laufenden Slots; am Slotende wird daraus der Bericht. */
    bericht_t  st;
    uint32_t   last[NT_STREAMS];
    uint8_t    arrive[NT_STREAMS];      /* erwarteter Senkeneingang */

    nt_cfg_t   cfg;
    slot_pos_t now = { -1, 0, 0 };
    slot_win_t win = { 0, 0, 0, 0 };
    int32_t    cur = -2;

    st = (bericht_t) { .first_err = -1 };
    for (uint i = 0; i < NT_STREAMS; ++i) {
        st.first[i] = -1;
        last[i] = 0;
        arrive[i] = 0;
    }

    printf("Knotentest: %u Slots, Senke.\n", total);

    multicore_launch_core1(kern1);

    while (true) {
        const uint64_t t = time_us_64();
        const bool boundary = (t >= win.end);

        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            uint32_t value;

            while (senke_empfangen(d, &value)) {
                const uint32_t payload =
                    value & ((1u << PAYLOAD_BITS) - 1u);
                const uint i = payload >> 18;

                if (cur < 0 || ((st.expect >> i) & 1u) == 0u ||
                    arrive[i] != d) {
                    st.stray++;
                    if (st.first_err < 0) {
                        st.first_err = (int32_t) ((uint32_t) t - win.begin32);
                    }
                    continue;
                }

                const uint32_t seq = payload & NT_SEQ_MASK;

                if (st.first[i] < 0) {
                    st.first[i] = (int32_t) seq;
                } else if (seq != ((last[i] + 1u) & NT_SEQ_MASK)) {
                    st.gaps[i]++;
                    if (st.first_err < 0) {
                        st.first_err = (int32_t) ((uint32_t) t - win.begin32);
                    }
                }

                last[i] = seq;
                st.count[i]++;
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

        slot_pos(t, total, &now);
        senke_rearm();

        cur = now.global;
        st  = (bericht_t) { .first_err = -1 };
        for (uint i = 0; i < NT_STREAMS; ++i) {
            st.first[i] = -1;
            last[i] = 0;
        }

        if (cur >= 0) {
            uint8_t outs[CUBE_DIMENSIONS];

            nt_cfg_at(now.slot, &cfg);
            const uint m = nt_bits(cfg.dut, false, outs);

            for (uint o = 0; o < m; ++o) {
                const uint sd = nt_sink_dim(cfg.dut, outs[o]);

                /* Weitergeleitet nur, wenn nicht alles lokal bleibt. */
                if (cfg.local_pct < 100u) {
                    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                        if ((cfg.inmask >> d) & 1u) {
                            const uint i = nt_stream(NT_KIND_FORWARD, d, outs[o]);
                            st.expect |= 1ull << i;
                            arrive[i] = (uint8_t) sd;
                        }
                    }
                }

                if (cfg.inject) {
                    const uint i = nt_stream(NT_KIND_INJECT, 0u, outs[o]);
                    st.expect |= 1ull << i;
                    arrive[i] = (uint8_t) sd;
                }
            }
        }

        slot_window(0, now.global, &win);
    }
}
