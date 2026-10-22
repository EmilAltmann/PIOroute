#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "bench.h"
#include "bericht.h"
#include "senke.h"

/**
 * @file sink/modus_bench.c
 * @brief Einzelpfad-Benchmark, Senke: Ziel von 64 der 152 Pfade.
 *
 * ============================================================
 * Einzelpfad-Benchmark -- Senkenseite
 * ============================================================
 *
 * Die Senke ist Ziel von 64 der 152 Pfade: 24 davon kommen von
 * der Quelle, die uebrigen 40 von einem einspeisenden
 * Transitknoten.
 *
 * Sie muss dabei wissen, WIE VIELE Token dem Paket noch vorstehen.
 * Das haengt am Startknoten -- ein bei 1101 eingespeistes Paket hat
 * nur einen Knoten passiert, ein Quellpaket vier. Aus dem Pfad des
 * Slots folgt beides, deshalb braucht es dafuer keinen eigenen
 * Schalter.
 */

/**
 * @brief Slotbericht der Senke, von Kern 0 an Kern 1.
 */
typedef struct {
    uint16_t slot;                /**< Slot im Durchlauf */
    uint16_t pass;                /**< Durchlauf seit dem Reset */
    uint32_t rx;                  /**< zugestellte bzw. empfangene Pakete */
    uint32_t maxseq;              /**< groesste gesehene Nummer */
    uint32_t gaps;                /**< Folgeluecken */
    int32_t  first;               /**< erste gesehene Nummer, -1 = keine */
    uint32_t stray;               /**< fremd zugestellte Pakete */
    uint32_t stray_mask;    /**< Kennungen der fremden Pakete */
    uint32_t stray_dim;     /**< Eingaenge, auf denen sie ankamen */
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
            bench_path_t p;
            char weg[32], von[8], nach[8];

            bench_path_at(b.slot, &p);
            bench_path_str(&p, weg);
            addr_str(p.start, von);
            addr_str(p.target, nach);

            if (p.target == SINK_ADDRESS) {
                printf("BENCH slot=%u durchlauf=%u von=%s nach=%s "
                       "weg=%s hops=%u empfangen=%lu gesendet=%lu "
                       "luecken=%lu erste=%ld\n",
                       (unsigned) b.slot, (unsigned) b.pass,
                       von, nach, weg, (unsigned) p.hops,
                       (unsigned long) b.rx,
                       (unsigned long) (b.rx ? b.maxseq + 1u : 0u),
                       (unsigned long) b.gaps,
                       (long) b.first);
            }

            if (b.stray) {
                printf("BENCHSTRAY slot=%u knoten=1111 weg=%s n=%lu "
                       "kennungen=%04lx eingaenge=%lx\n",
                       (unsigned) b.slot, weg,
                       (unsigned long) b.stray,
                       (unsigned long) b.stray_mask,
                       (unsigned long) b.stray_dim);
            }
        }

        tight_loop_contents();
    }
}

void modus_lauf(void)
{
    bench_path_t path = { 0 };
    slot_pos_t   now  = { -1, 0, 0 };
    slot_win_t   win  = { 0, 0, 0, 0 };

    bool    is_rx = false;
    uint    shift = 0;
    uint    want_dim = 0;
    int32_t cur = -2;

    uint32_t rx = 0, maxseq = 0, gaps = 0, lastseq = 0;
    uint32_t stray = 0, stray_mask = 0, stray_dim = 0;
    int32_t  firstseq = -1;
    bool     first = true;

    printf("Einzelpfad-Benchmark: %u Pfade (Selbstpruefung %u), "
           "Slot %u ms. Ziel von 64 Pfaden.\n",
           (unsigned) BENCH_PATHS, bench_count(), (unsigned) SLOT_MS);

    multicore_launch_core1(kern1);

    while (true) {
        const uint64_t t = time_us_64();
        const bool boundary = (t >= win.end);

        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            uint32_t value;

            while (senke_empfangen(d, &value)) {
                const uint32_t payload =
                    (value >> shift) & ((1u << PAYLOAD_BITS) - 1u);

                const uint marker = (payload >> 20) & 0xfu;

                if (!is_rx || d != want_dim || marker != path.start) {
                    stray++;
                    stray_mask |= 1u << marker;
                    stray_dim  |= 1u << d;
                    continue;
                }

                const uint32_t seq = payload & 0x0fffffu;

                if (first) {
                    firstseq = (int32_t) seq;
                } else if (seq != ((lastseq + 1u) & 0x0fffffu)) {
                    gaps++;
                }

                first   = false;
                lastseq = seq;

                if (seq > maxseq) {
                    maxseq = seq;
                }

                rx++;
            }
        }

        if (!boundary) {
            continue;
        }

        if (cur >= 0 && (is_rx || stray)) {
            const bericht_t b = {
                .slot       = now.slot,
                .pass       = now.pass,
                .rx         = rx,
                .maxseq     = maxseq,
                .gaps       = gaps,
                .first      = firstseq,
                .stray      = stray,
                .stray_mask = stray_mask,
                .stray_dim  = stray_dim,
            };
            BERICHT_ABLEGEN(bericht, bericht_nr, b);
        }

        slot_pos(t, BENCH_PATHS, &now);

        senke_rearm();

        cur = now.global;

        rx = 0; maxseq = 0; gaps = 0; lastseq = 0;
        stray = 0; stray_mask = 0; stray_dim = 0;
        firstseq = -1; first = true;

        const bool valid = (now.global >= 0) &&
                           bench_path_at(now.slot, &path);

        is_rx = valid && (path.target == SINK_ADDRESS);

        /* Auf welchem Eingang das Paket ankommen MUSS. */
        want_dim = is_rx ? path.dim[path.hops - 1u] : 0u;
        shift    = is_rx ? bench_payload_shift(&path) : 0u;

        slot_window(0, now.global, &win);
    }
}
