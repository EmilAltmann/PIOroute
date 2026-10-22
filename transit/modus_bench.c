#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "bench.h"
#include "bericht.h"
#include "knoten.h"

/**
 * @file transit/modus_bench.c
 * @brief Einzelpfad-Benchmark, Transitknoten: Sender, Empfaenger oder Durchgang.
 *
 * ============================================================
 * Einzelpfad-Benchmark -- Transitknoten
 * ============================================================
 *
 * Jeder Transitknoten hat in jedem Slot genau eine von drei
 * Rollen, und er leitet sie allein aus seiner Uhr ab:
 *
 *   Sender      der Pfad beginnt hier -- einspeisen, so schnell
 *               es geht
 *   Empfaenger  der Pfad endet hier -- lokal zugestellte Pakete
 *               zaehlen und auf Lueckenlosigkeit pruefen
 *   Durchgang   weder noch. Liegt er auf dem Weg, arbeitet die
 *               PIO ohne die CPU; liegt er daneben, darf bei ihm
 *               NICHTS ankommen.
 *
 * Der dritte Fall ist der wertvollste: Ein Knoten, der fremden
 * Verkehr zugestellt bekommt, meldet das als BENCHSTRAY mitsamt
 * der Absenderkennung.
 */

/**
 * @brief Empfangszaehler eines Slots.
 */
typedef struct {
    uint32_t rx;                  /**< zugestellte bzw. empfangene Pakete */
    uint32_t maxseq;              /**< groesste gesehene Nummer */
    uint32_t gaps;                /**< Folgeluecken */
    uint32_t lastseq;             /**< zuletzt gesehene Nummer */
    uint32_t stray;               /**< fremd zugestellte Pakete */
    uint32_t stray_mask;          /**< Kennungen der fremden Pakete als Bitmaske */
    /**
     * Die ERSTE gesehene Sequenznummer. Sie trennt zwei
     * Verlustarten, die in einer blossen Zahl gleich aussehen:
     * Steht dort 0, begann der Strom lueckenlos und was fehlt, ging
     * unterwegs verloren. Steht dort etwas anderes, hat der
     * Empfaenger den Anfang des Slots verpasst -- ein Problem der
     * Synchronisation, nicht der Uebertragung.
     */
    int32_t  firstseq;      /**< -1 = noch nichts gesehen */
    bool     first;               /**< noch kein Paket gesehen? */
} empfang_t;

/**
 * @brief Slotbericht des Transitknotens, von Kern 0 an Kern 1.
 */
typedef struct {
    uint16_t  slot;               /**< Slot im Durchlauf */
    uint16_t  pass;               /**< Durchlauf seit dem Reset */
    uint8_t   role;         /**< 1 Sender, 2 Empfaenger, 0 Durchgang */
    empfang_t rx;                 /**< Empfangszaehler des Slots */
    uint32_t  sent;               /**< gesendete Pakete */
    uint32_t  full;               /**< wie oft die Sende- bzw. Einspeise-FIFO voll war */
    uint32_t  loops;              /**< Durchlaeufe der Sendeschleife */
} bericht_t;

static bericht_t         bericht;     /**< Ablage des letzten Slotberichts */
static volatile uint32_t bericht_nr;  /**< Nummer des letzten Berichts */

/**
 * @brief Kern 1: Slotberichte ausgeben (BENCHTX, BENCH, BENCHSTRAY).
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
            bench_path_t p;
            char weg[32], von[8], nach[8];

            bench_path_at(b.slot, &p);
            bench_path_str(&p, weg);
            addr_str(p.start, von);
            addr_str(p.target, nach);

            if (b.role == 1u) {
                printf("BENCHTX slot=%u durchlauf=%u von=%s nach=%s "
                       "weg=%s hops=%u gesendet=%lu stau=%lu "
                       "takte=%lu\n",
                       (unsigned) b.slot, (unsigned) b.pass,
                       von, nach, weg, (unsigned) p.hops,
                       (unsigned long) b.sent,
                       (unsigned long) b.full,
                       (unsigned long) b.loops);
            } else if (b.role == 2u) {
                /*
                 * gesendet folgt aus dem groessten gesehenen
                 * Zaehler -- der Sender beginnt in jedem Slot bei
                 * null. Damit steht der Verlust ohne Absprache
                 * zwischen beiden Seiten fest.
                 */
                printf("BENCH slot=%u durchlauf=%u von=%s nach=%s "
                       "weg=%s hops=%u empfangen=%lu gesendet=%lu "
                       "luecken=%lu erste=%ld\n",
                       (unsigned) b.slot, (unsigned) b.pass,
                       von, nach, weg, (unsigned) p.hops,
                       (unsigned long) b.rx.rx,
                       (unsigned long) (b.rx.rx ? b.rx.maxseq + 1u : 0u),
                       (unsigned long) b.rx.gaps,
                       (long) b.rx.firstseq);
            }

            if (b.rx.stray) {
                printf("BENCHSTRAY slot=%u knoten=%s weg=%s n=%lu "
                       "kennungen=%04lx\n",
                       (unsigned) b.slot, hier, weg,
                       (unsigned long) b.rx.stray,
                       (unsigned long) b.rx.stray_mask);
            }
        }

        tight_loop_contents();
    }
}

/**
 * @brief Lokal zugestellte Pakete abholen und einsortieren.
 *
 * @param p     Pfad des Slots.
 * @param is_rx Ist dieser Knoten das Ziel des Pfads?
 * @param shift Bitposition der Nutzlast (bench_payload_shift()).
 * @param s     Zaehler des Slots.
 */
static void abholen(
    const bench_path_t *p, bool is_rx, uint shift, empfang_t *s
) {
    uint32_t wort;

    while (knoten_empfangen(&wort)) {
        const uint32_t payload =
            (wort >> shift) & ((1u << PAYLOAD_BITS) - 1u);

        const uint marker = (payload >> 20) & 0xfu;

        if (!is_rx || marker != p->start) {
            s->stray++;
            s->stray_mask |= 1u << marker;
            continue;
        }

        const uint32_t seq = payload & 0x0fffffu;

        if (s->first) {
            s->firstseq = (int32_t) seq;
        } else if (seq != ((s->lastseq + 1u) & 0x0fffffu)) {
            s->gaps++;
        }

        s->first   = false;
        s->lastseq = seq;

        if (seq > s->maxseq) {
            s->maxseq = seq;
        }

        s->rx++;
    }
}

void modus_lauf(void)
{
    static const empfang_t leer = { 0, 0, 0, 0, 0, 0, -1, true };

    bench_path_t path = { 0 };
    slot_pos_t   now  = { -1, 0, 0 };
    slot_win_t   win  = { 0, 0, 0, 0 };
    empfang_t    st   = leer;

    bool    is_tx = false;
    bool    is_rx = false;
    uint    shift = 0;
    int32_t cur   = -2;

    uint32_t seq = 0, full = 0, loops = 0;

    printf("Einzelpfad-Benchmark: %u Pfade (Selbstpruefung %u), "
           "Slot %u ms.\n",
           (unsigned) BENCH_PATHS, bench_count(), (unsigned) SLOT_MS);
    printf("Einspeise-SM %u, Kennung dieses Knotens %x.\n",
           input_count, (unsigned) NODE_ADDRESS);

    multicore_launch_core1(kern1);

    while (true) {
        const uint64_t t = time_us_64();

        if (t >= win.end) {
            /*
             * Zuerst leeren, dann abrechnen: Was jetzt noch in der
             * FIFO liegt, gehoert zum ABGELAUFENEN Slot.
             */
            abholen(&path, is_rx, shift, &st);

            if (cur >= 0 && (is_tx || is_rx || st.stray)) {
                const bericht_t b = {
                    .slot  = now.slot,
                    .pass  = now.pass,
                    .role  = is_tx ? 1u : (is_rx ? 2u : 0u),
                    .rx    = st,
                    .sent  = seq,
                    .full  = full,
                    .loops = loops,
                };
                BERICHT_ABLEGEN(bericht, bericht_nr, b);
            }

            slot_pos(t, BENCH_PATHS, &now);

            knoten_rearm();

            cur   = now.global;
            seq   = 0;
            full  = 0;
            loops = 0;
            st    = leer;

            const bool valid = (now.global >= 0) &&
                               bench_path_at(now.slot, &path);

            is_tx = valid && (path.start  == (uint8_t) NODE_ADDRESS);
            is_rx = valid && (path.target == (uint8_t) NODE_ADDRESS);
            shift = valid ? bench_payload_shift(&path) : 0u;

            slot_window(0, now.global, &win);
            continue;
        }

        if (is_tx && slot_sending(&win, t)) {
            loops++;

            if (knoten_einspeisen_voll()) {
                full++;
            } else {
                knoten_einspeisen(bench_build(&path,
                                              bench_payload(NODE_ADDRESS,
                                                            seq)));
                seq++;
            }
        }

        abholen(&path, is_rx, shift, &st);
    }
}
