#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "nodetest.h"
#include "bericht.h"
#include "knoten.h"

/**
 * @file transit/modus_nodetest.c
 * @brief Knotentest, Transitknoten: als Pruefling zaehlen und einspeisen.
 *
 * ============================================================
 * Knotentest -- Transitknoten
 * ============================================================
 *
 * Ist dieser Knoten der Pruefling des Slots, zaehlt er die lokal
 * zugestellten Pakete je Eingang, prueft ihre Folge und speist auf
 * Wunsch selbst ein, reihum ueber alle Ausgaenge.
 *
 * Ist er es nicht, leitet seine PIO hoechstens einen einzelnen
 * Zubringer- oder Abflussstrom weiter. Bei ihm darf dann NICHTS
 * lokal ankommen; was doch ankommt, meldet er als NTSTRAY. Damit
 * faellt auch auf, wenn der Pruefling Verkehr in die falsche
 * Richtung schickt.
 */

/**
 * @brief Slotbericht des Transitknotens, von Kern 0 an Kern 1.
 */
typedef struct {
    uint16_t slot;                /**< Slot im Durchlauf */
    uint16_t pass;                /**< Durchlauf seit dem Reset */
    bool     dut;                 /**< ist dieser Knoten der Pruefling des Slots? */
    uint32_t rx[CUBE_DIMENSIONS];       /**< lokal empfangen je Eingang */
    uint32_t gaps[CUBE_DIMENSIONS];  /**< Folgeluecken je Eintrag */
    int32_t  first[CUBE_DIMENSIONS];  /**< erste gesehene Nummer je Eintrag, -1 = keine */
    uint32_t inj[CUBE_DIMENSIONS];      /**< eingespeist je Ausgang */
    uint32_t inj_full;            /**< wie oft die Einspeise-FIFO voll war */
    uint32_t stray;               /**< fremd zugestellte Pakete */
    int32_t  first_err;           /**< us ab Slotbeginn bis zum ersten Fehler, -1 = keiner */
    uint32_t word;                /**< rohes Wort des ersten fremden Pakets */
    uint32_t pc_err;              /**< Programmzaehler beim ersten Fehler (knoten_pcs()) */
    uint32_t pc_end;              /**< Programmzaehler am Slotende (knoten_pcs()) */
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
    char hier[8];

    addr_str(NODE_ADDRESS, hier);

    while (true) {
        if (BERICHT_NEU(bericht_nr, gesehen)) {
            version_melden(&berichte, hier);

            const bericht_t b = bericht;
            nt_cfg_t c;
            char msk[8];

            nt_cfg_at(b.slot, &c);
            addr_str(c.inmask, msk);

            if (b.dut) {
                printf("NTDUT slot=%u durchlauf=%u knoten=%s eingaenge=%s "
                       "lokal=%u einspeisen=%u empfangen=",
                       (unsigned) b.slot, (unsigned) b.pass,
                       hier, msk, (unsigned) c.local_pct,
                       (unsigned) c.inject);

                for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                    printf("%s%u:%lu:%lu:%ld", d ? "," : "", d,
                           (unsigned long) b.rx[d],
                           (unsigned long) b.gaps[d],
                           (long) b.first[d]);
                }

                printf(" eingespeist=");
                for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                    printf("%s%u:%lu", d ? "," : "", d,
                           (unsigned long) b.inj[d]);
                }

                printf(" einspeise_stau=%lu fremd=%lu erster_fehler_us=%ld "
                       "wort=%08lx pc_fehler=%08lx pc_ende=%08lx\n",
                       (unsigned long) b.inj_full,
                       (unsigned long) b.stray,
                       (long) b.first_err,
                       (unsigned long) b.word,
                       (unsigned long) b.pc_err,
                       (unsigned long) b.pc_end);
            } else if (b.stray) {
                char dut[8];

                addr_str(c.dut, dut);
                printf("NTSTRAY slot=%u durchlauf=%u knoten=%s dut=%s n=%lu "
                       "erster_fehler_us=%ld wort=%08lx\n",
                       (unsigned) b.slot, (unsigned) b.pass,
                       hier, dut, (unsigned long) b.stray,
                       (long) b.first_err,
                       (unsigned long) b.word);
            }
        }

        tight_loop_contents();
    }
}

void modus_lauf(void)
{
    const uint total = nt_slots();

    nt_cfg_t   cfg = { 0, 0, 0, 0 };
    slot_pos_t now = { -1, 0, 0 };
    slot_win_t win = { 0, 0, 0, 0 };
    int32_t    cur = -2;
    bool       is_dut = false;

    /* Zaehler des laufenden Slots; am Slotende wird daraus der Bericht. */
    bericht_t st = { 0 };
    uint32_t  last[CUBE_DIMENSIONS];
    uint32_t  inj_seq[CUBE_DIMENSIONS];
    uint32_t  inj_tpl[CUBE_DIMENSIONS];
    uint      inj_sh[CUBE_DIMENSIONS];
    uint8_t   outs[CUBE_DIMENSIONS];
    uint      nouts = 0, inj_rr = 0;

    printf("Knotentest: %u Slots, Einspeise-SM %u.\n", total, input_count);

    multicore_launch_core1(kern1);

    while (true) {
        const uint64_t t   = time_us_64();
        const uint32_t t32 = (uint32_t) t;

        if (t >= win.end) {
            if (cur >= 0) {
                st.slot   = now.slot;
                st.pass   = now.pass;
                st.dut    = is_dut;
                st.pc_end = knoten_pcs();
                BERICHT_ABLEGEN(bericht, bericht_nr, st);
            }

            slot_pos(t, total, &now);
            knoten_rearm();

            cur = now.global;
            st  = (bericht_t) { .first_err = -1 };
            for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                st.first[d] = -1;
                last[d] = 0;
                inj_seq[d] = 0;
            }
            inj_rr = 0;

            is_dut = false;

            if (cur >= 0) {
                nt_cfg_at(now.slot, &cfg);
                is_dut = (cfg.dut == (uint8_t) NODE_ADDRESS);

                if (is_dut) {
                    nouts = nt_bits(NODE_ADDRESS, false, outs);

                    for (uint o = 0; o < nouts; ++o) {
                        uint8_t eg[CUBE_DIMENSIONS];
                        const uint m = nt_egress_dims(NODE_ADDRESS,
                                                      outs[o], eg);
                        inj_tpl[o] = wl_template(NODE_ADDRESS, eg, m,
                                                 false, &inj_sh[o]);
                    }
                }
            }

            slot_window(0, now.global, &win);
            continue;
        }

        uint32_t word;

        while (knoten_empfangen(&word)) {
            const uint32_t payload = word & ((1u << PAYLOAD_BITS) - 1u);
            const uint stream = payload >> 18;
            const uint kind = stream >> 4;
            const uint in = (stream >> 2) & 3u;

            if (!is_dut || kind != NT_KIND_LOCAL ||
                ((cfg.inmask >> in) & 1u) == 0u) {
                st.stray++;
                if (st.first_err < 0) {
                    st.first_err = (int32_t) (t32 - win.begin32);
                    st.word      = word;
                    st.pc_err    = knoten_pcs();
                }
                continue;
            }

            const uint32_t seq = payload & NT_SEQ_MASK;

            if (st.first[in] < 0) {
                st.first[in] = (int32_t) seq;
            } else if (seq != ((last[in] + 1u) & NT_SEQ_MASK)) {
                st.gaps[in]++;
                if (st.first_err < 0) {
                    st.first_err = (int32_t) (t32 - win.begin32);
                    st.word      = word;
                    st.pc_err    = knoten_pcs();
                }
            }

            last[in] = seq;
            st.rx[in]++;
        }

        /*
         * Einspeisen nur im Sendefenster, damit am Slotende nichts
         * mehr unterwegs ist, wenn alle neu aufsetzen.
         */
        if (is_dut && cfg.inject && slot_sending(&win, t)) {
            if (knoten_einspeisen_voll()) {
                st.inj_full++;
            } else {
                const uint o = inj_rr;
                const uint d = outs[o];
                const uint stream = nt_stream(NT_KIND_INJECT, 0u, d);

                inj_rr = (o + 1u == nouts) ? 0u : o + 1u;

                knoten_einspeisen(inj_tpl[o] |
                                  (nt_payload(stream, inj_seq[d])
                                   << inj_sh[o]));
                inj_seq[d]++;
                st.inj[d]++;
            }
        }
    }
}
