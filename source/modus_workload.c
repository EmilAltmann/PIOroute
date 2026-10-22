#include <stdio.h>
#include <math.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "bericht.h"
#include "quelle.h"

/**
 * @file source/modus_workload.c
 * @brief Lastbetrieb, Quellseite: Anfragen mit Poisson-Abstaenden an zufaellige Ziele.
 *
 * ============================================================
 * Lastbetrieb -- Quelle als Client
 * ============================================================
 *
 * Erzeugt Anfragen an zufaellig gewaehlte Transitknoten, mit
 * Poisson-verteilten Abstaenden um die Angebotslast des Slots.
 *
 * Ist die Sende-FIFO des noetigen Links voll, wartet die Quelle --
 * auch mit allen folgenden Anfragen. Das ist Absicht: Ein Client,
 * der an einem verstopften Server haengt, bremst. Die Differenz
 * zwischen angebotener und tatsaechlich gesendeter Rate ist damit
 * selbst ein Messwert.
 */

/**
 * @brief Slotbericht der Quelle, von Kern 0 an Kern 1.
 */
typedef struct {
    uint16_t slot;                /**< Slot im Durchlauf */
    uint16_t pass;                /**< Durchlauf seit dem Reset */
    uint32_t sent;                /**< gesendete Pakete */
    uint32_t full;              /**< wie oft die Sende-FIFO voll war */
    uint32_t late_us;           /**< groesster Rueckstand hinter dem Plan */
    uint32_t target[16];        /**< Anfragen je Ziel */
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
            printf("=== Lastbetrieb neu gestartet (Reset %lu) ===\n",
                   (unsigned long) resets);
        }

        if (BERICHT_NEU(bericht_nr, gesehen)) {
            version_melden(&berichte, "0000");

            const bericht_t b = bericht;

            printf("WLTX slot=%u durchlauf=%u rot=%u ziele_maske=%04x route=%s angebot=%lu "
                   "gesendet=%lu stau=%lu rueckstand_us=%lu ziele=",
                   (unsigned) b.slot, (unsigned) b.pass, (unsigned) WL_ROT,
                   (unsigned) WL_TARGET_MASK,
                   wl_strategy_name(wl_strategy(b.slot)),
                   (unsigned long) wl_rate[wl_level(b.slot)],
                   (unsigned long) b.sent,
                   (unsigned long) b.full,
                   (unsigned long) b.late_us);

            for (uint x = 1; x < 15u; ++x) {
                printf("%s%lu", x > 1u ? "," : "",
                       (unsigned long) b.target[x]);
            }
            printf("\n");
        }

        quelle_konsole();
        tight_loop_contents();
    }
}

/** Exponentialverteilung als Tabelle, Q8 (256 = Mittelwert 1). */
static uint16_t wl_exp_q8[256];

/**
 * @brief Tabelle der Exponentialverteilung fuellen (einmal beim Start).
 *
 * Exponentialverteilung als Tabelle, Q8 (256 = Mittelwert 1). logf
 * kostet auf dem M0+ ohne FPU einige Mikrosekunden -- bei 250 000
 * Anfragen je Sekunde bleiben pro Anfrage vier. Einmal beim Start
 * ausgerechnet, ist es ein Tabellenzugriff.
 */
static void wl_init_exp(void)
{
    for (uint i = 0; i < 256u; ++i) {
        const float u = ((float) i + 0.5f) / 256.0f;
        wl_exp_q8[i] = (uint16_t) (-logf(u) * 256.0f + 0.5f);
    }
}

void modus_lauf(void)
{
    /* Je Ziel: Vorlage, Lage der Nutzlast, erster Link. */
    uint32_t tpl[16];
    uint     pshift[16];
    uint     first_dim[16];
    uint32_t seq[16];

    slot_pos_t now;
    slot_win_t win;
    bericht_t  st = { 0 };
    int32_t    cur = -2;
    uint32_t   rng = 0x2545f491u;

    uint32_t rate = 0;
    uint64_t interval_q8 = 0;
    uint64_t next_q8 = 0;
    uint64_t late_max = 0;

    bool     pending = false;
    uint     target = 1;

    /* Zugelassene Ziele (WL_TARGET_MASK). */
    uint8_t  targets[14];
    uint     ntargets = 0;

    for (uint x = 1; x < 15u; ++x) {
        if ((WL_TARGET_MASK >> x) & 1u) {
            targets[ntargets++] = (uint8_t) x;
        }
    }

    wl_init_exp();

    printf("\n");
    printf("=== Lastbetrieb: Anfrage -> Antwort ===\n");
    printf("%u Slots = %u Laststufen x %u Routingstrategien, "
           "Slot %u ms, ein Durchlauf %u s.\n",
           (unsigned) WL_SLOTS, (unsigned) WL_LEVELS,
           (unsigned) WL_STRATEGIES, (unsigned) SLOT_MS,
           (unsigned) (WL_SLOTS * SLOT_MS / 1000u));
    printf("Ziele %04x, nur e-cube: %u, Rotation %u.\n",
           (unsigned) WL_TARGET_MASK, (unsigned) WL_ECUBE_ONLY,
           (unsigned) WL_ROT);
    printf("Bearbeitungszeit je Knoten 0..%u us. "
           "'r' setzt den Wuerfel zurueck.\n",
           (unsigned) WL_DELAY_MAX_US);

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
                st.late_us = (uint32_t) (late_max >> 8);
                BERICHT_ABLEGEN(bericht, bericht_nr, st);
            }

            slot_pos(time_us_64() - t0, WL_SLOTS, &now);

            quelle_rearm();

            cur      = now.global;
            st       = (bericht_t) { .slot = now.slot, .pass = now.pass };
            late_max = 0;
            pending  = false;

            for (uint x = 0; x < 16u; ++x) {
                seq[x] = 0;
            }

            slot_window(t0, now.global, &win);

            if (cur >= 0) {
                const uint strat = wl_strategy(now.slot);

                for (uint x = 1; x < 15u; ++x) {
                    uint8_t dims[4];
                    const uint k = wl_request_dims(strat, x, dims);

                    tpl[x] = wl_template(0u, dims, k, true, &pshift[x]);
                    first_dim[x] = dims[0];
                }

                rate = wl_rate[wl_level(now.slot)];
                interval_q8 = rate ? ((1000000ull << 8) / rate) : 0u;
                next_q8 = win.send_a << 8;
            }

            continue;
        }

        if (cur < 0 || !slot_sending(&win, t)) {
            continue;
        }

        if (!pending) {
            /* Poisson: naechster Zeitpunkt aus der Tabelle. */
            if (rate) {
                const uint64_t t_q8 = t << 8;

                if (t_q8 < next_q8) {
                    continue;
                }

                if (t_q8 - next_q8 > late_max) {
                    late_max = t_q8 - next_q8;
                }

                next_q8 += (interval_q8 *
                            wl_exp_q8[wl_rand(&rng) & 0xffu]) >> 8;
            }

            target  = targets[wl_below(wl_rand(&rng), ntargets)];
            pending = true;
        }

        const uint dim = first_dim[target];

        if (!quelle_link_frei(dim)) {
            st.full++;
            continue;
        }

        quelle_senden(dim, tpl[target] |
                           (wl_request_payload(target, seq[target])
                            << pshift[target]));

        seq[target]++;
        st.target[target]++;
        st.sent++;
        pending = false;
    }
}
