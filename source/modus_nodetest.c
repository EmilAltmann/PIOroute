#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "nodetest.h"
#include "bericht.h"
#include "quelle.h"

/**
 * @file source/modus_nodetest.c
 * @brief Knotentest, Quellseite: je Eingang des Pruefling ein Zubringerstrom.
 *
 * ============================================================
 * Knotentest -- Quelle befeuert alle Eingaenge des Pruefling
 * ============================================================
 *
 * Je aktivem Eingang ein Zubringer auf einem eigenen Quell-Link.
 * Die Schleife bedient die Zubringer reihum und blockiert nie: Ist
 * eine FIFO voll, kommt der naechste dran. So staut ein langsamer
 * Eingang die anderen nicht, und X bekommt wirklich auf allen
 * Eingaengen gleichzeitig Last.
 */

/**
 * @brief Slotbericht der Quelle, von Kern 0 an Kern 1.
 */
typedef struct {
    uint16_t slot;                /**< Slot im Durchlauf */
    uint16_t pass;                /**< Durchlauf seit dem Reset */
    uint32_t full;              /**< wie oft eine Sende-FIFO voll war */
    uint32_t sent[NT_STREAMS];  /**< gesendet je Strom */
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
            printf("=== Knotentest neu gestartet (Reset %lu) ===\n",
                   (unsigned long) resets);
        }

        if (BERICHT_NEU(bericht_nr, gesehen)) {
            version_melden(&berichte, "0000");

            const bericht_t b = bericht;
            nt_cfg_t c;
            char dut[8], msk[8];

            nt_cfg_at(b.slot, &c);
            addr_str(c.dut, dut);
            addr_str(c.inmask, msk);

            printf("NTTX slot=%u durchlauf=%u dut=%s eingaenge=%s "
                   "lokal=%u einspeisen=%u stau=%lu s=",
                   (unsigned) b.slot, (unsigned) b.pass,
                   dut, msk, (unsigned) c.local_pct, (unsigned) c.inject,
                   (unsigned long) b.full);

            bool first = true;
            for (uint i = 0; i < NT_STREAMS; ++i) {
                if (b.sent[i]) {
                    printf("%s%u:%lu", first ? "" : ",", i,
                           (unsigned long) b.sent[i]);
                    first = false;
                }
            }
            printf("\n");
        }

        quelle_konsole();
        tight_loop_contents();
    }
}

void modus_lauf(void)
{
    const uint total = nt_slots();

    /* Je Zubringer (hoechstens drei). */
    uint     f_in[CUBE_DIMENSIONS];         /* Eingangsdimension bei X */
    uint     f_link[CUBE_DIMENSIONS];       /* Quell-Link */
    uint32_t f_tpl_local[CUBE_DIMENSIONS];
    uint     f_sh_local[CUBE_DIMENSIONS];
    uint32_t f_tpl_fwd[CUBE_DIMENSIONS][CUBE_DIMENSIONS];
    uint     f_acc[CUBE_DIMENSIONS];
    uint     f_rr[CUBE_DIMENSIONS];
    uint     nfeeds = 0;

    uint8_t  outs[CUBE_DIMENSIONS];
    uint     nouts = 0;
    uint     pct = 0;

    uint32_t seq[NT_STREAMS];

    slot_pos_t now;
    slot_win_t win;
    bericht_t  st = { 0 };
    nt_cfg_t   cfg;
    int32_t    cur = -2;

    printf("\n");
    printf("=== Knotentest ===\n");
    printf("Pruefling %s, %u Slots je Durchlauf (%u s).\n",
           NT_DUT ? "fest" : "alle vierzehn nacheinander",
           total, total * SLOT_MS / 1000u);
    printf("'r' setzt den Wuerfel zurueck.\n");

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

            if (cur >= 0) {
                BERICHT_ABLEGEN(bericht, bericht_nr, st);
            }

            slot_pos(time_us_64() - t0, total, &now);
            quelle_rearm();

            cur    = now.global;
            st     = (bericht_t) { .slot = now.slot, .pass = now.pass };
            nfeeds = 0;
            for (uint i = 0; i < NT_STREAMS; ++i) {
                seq[i] = 0;
            }

            if (cur >= 0) {
                nt_cfg_at(now.slot, &cfg);
                pct   = cfg.local_pct;
                nouts = nt_bits(cfg.dut, false, outs);

                for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                    if (((cfg.inmask >> d) & 1u) == 0u) {
                        continue;
                    }

                    uint8_t feed[CUBE_DIMENSIONS], all[CUBE_DIMENSIONS];
                    const uint k = nt_feed_dims(cfg.dut, d, feed);
                    uint sh;

                    f_in[nfeeds]   = d;
                    f_link[nfeeds] = feed[0];
                    f_tpl_local[nfeeds] = wl_template(0u, feed, k, true,
                                                      &f_sh_local[nfeeds]);

                    for (uint o = 0; o < nouts; ++o) {
                        uint8_t eg[CUBE_DIMENSIONS];
                        const uint m = nt_egress_dims(cfg.dut, outs[o], eg);

                        for (uint h = 0; h < k; ++h) all[h] = feed[h];
                        for (uint h = 0; h < m; ++h) all[k + h] = eg[h];

                        f_tpl_fwd[nfeeds][o] =
                            wl_template(0u, all, k + m, false, &sh);
                    }

                    f_acc[nfeeds] = 0;
                    f_rr[nfeeds]  = 0;
                    nfeeds++;
                }
            }

            slot_window(t0, now.global, &win);
            continue;
        }

        if (cur < 0 || !slot_sending(&win, t)) {
            continue;
        }

        for (uint f = 0; f < nfeeds; ++f) {
            const uint link = f_link[f];

            if (!quelle_link_frei(link)) {
                st.full++;
                continue;
            }

            /*
             * Lokalanteil gleichmaessig verteilt: Bei 50 % wechseln
             * lokal und weiter einander ab, statt in Bloecken zu
             * kommen.
             */
            uint32_t word;
            uint stream;

            f_acc[f] += pct;

            if (f_acc[f] >= 100u) {
                f_acc[f] -= 100u;
                stream = nt_stream(NT_KIND_LOCAL, f_in[f], 0u);
                word = f_tpl_local[f] |
                       (nt_payload(stream, seq[stream]) << f_sh_local[f]);
            } else {
                const uint o = f_rr[f];
                f_rr[f] = (o + 1u == nouts) ? 0u : o + 1u;
                stream = nt_stream(NT_KIND_FORWARD, f_in[f], outs[o]);
                word = f_tpl_fwd[f][o] |
                       (nt_payload(stream, seq[stream])
                        << (TOKEN_BITS * CUBE_DIMENSIONS));
            }

            quelle_senden(link, word);

            seq[stream]++;
            st.sent[stream]++;
        }
    }
}
