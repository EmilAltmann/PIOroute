#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "bericht.h"
#include "knoten.h"

/**
 * @file transit/modus_workload.c
 * @brief Lastbetrieb, Transitknoten: Anfragen annehmen, nach zufaelliger Zeit antworten.
 *
 * ============================================================
 * Lastbetrieb -- Transitknoten als Server
 * ============================================================
 *
 * Kern 0 macht drei Dinge reihum, keines davon blockierend:
 *
 *   1. lokal zugestellte Anfragen abholen und mit einer
 *      zufaelligen Faelligkeit in die Warteschlange stellen
 *   2. die aelteste faellige Antwort einspeisen, sofern der
 *      Einspeiser Platz hat
 *   3. an der Slotgrenze abrechnen und neu aufsetzen
 *
 * Nebenbei leitet die PIO weiter, was nur durchlaeuft -- ohne die
 * CPU. Genau dort entsteht die Konkurrenz: Der Einspeiser bekommt
 * den internen Link nur, wenn der Token bei ihm vorbeikommt, und
 * muss ihn mit den Eingangsstufen teilen.
 *
 * "warte" ist die Zeit von der Faelligkeit einer Antwort bis zu
 * ihrer Uebergabe an den Einspeiser. Bei leerem Netz bleibt sie
 * nahe null; waechst sie, staut sich das Netz hinter diesem
 * Knoten.
 */

/**
 * @brief Slotbericht des Transitknotens, von Kern 0 an Kern 1.
 */
typedef struct {
    uint16_t slot;                /**< Slot im Durchlauf */
    uint16_t pass;                /**< Durchlauf seit dem Reset */
    uint32_t rx;                  /**< zugestellte bzw. empfangene Pakete */
    uint32_t gaps;                /**< Folgeluecken */
    int32_t  first;               /**< erste gesehene Nummer, -1 = keine */
    uint32_t answered;            /**< beantwortete Anfragen */
    uint32_t dropped;             /**< verworfene Anfragen (Warteschlange voll) */
    uint32_t open;                /**< bei Slotende unbeantwortete Anfragen */
    uint32_t wait_sum;            /**< Summe der Wartezeiten in us */
    uint32_t wait_max;            /**< laengste Wartezeit in us */
    uint32_t queue_max;           /**< laengste Warteschlange */
    uint32_t stray;               /**< fremd zugestellte Pakete */
    uint32_t stray_req;     /**< Bitmaske: fremde Ziele */
    int32_t  first_err;     /**< us ab Slotbeginn, -1 = keiner */
    /**
     * Momentaufnahmen fuer die Fehlersuche: das rohe Wort des ersten
     * fremden Pakets, die Programmzaehler aller State-Machines in dem
     * Augenblick -- und noch einmal am Slotende, wenn das Netz
     * eigentlich leer ist. Steht dort eine Eingangsstufe mitten im
     * Paket (PC 5), hat sie einen Strobe verloren und wartet auf
     * einen, der nie kommt.
     */
    uint32_t word;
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

            printf("WLNODE slot=%u durchlauf=%u knoten=%s route=%s "
                   "angebot=%lu anfragen=%lu luecken=%lu erste=%ld "
                   "antworten=%lu verworfen=%lu offen=%lu "
                   "warte_mittel=%lu warte_max=%lu schlange_max=%lu "
                   "fremd=%lu fremde_ziele=%04lx erster_fehler_us=%ld "
                   "wort=%08lx pc_fehler=%08lx pc_ende=%08lx\n",
                   (unsigned) b.slot, (unsigned) b.pass, hier,
                   wl_strategy_name(wl_strategy(b.slot)),
                   (unsigned long) wl_rate[wl_level(b.slot)],
                   (unsigned long) b.rx,
                   (unsigned long) b.gaps,
                   (long) b.first,
                   (unsigned long) b.answered,
                   (unsigned long) b.dropped,
                   (unsigned long) b.open,
                   (unsigned long) (b.answered ? b.wait_sum / b.answered
                                               : 0u),
                   (unsigned long) b.wait_max,
                   (unsigned long) b.queue_max,
                   (unsigned long) b.stray,
                   (unsigned long) b.stray_req,
                   (long) b.first_err,
                   (unsigned long) b.word,
                   (unsigned long) b.pc_err,
                   (unsigned long) b.pc_end);
        }

        tight_loop_contents();
    }
}

void modus_lauf(void)
{
    uint32_t diag_word = 0, diag_pc_err = 0;

    /* Warteschlange offener Anfragen: Faelligkeit und Nummer. */
    static uint32_t q_due[WL_QUEUE];
    static uint32_t q_seq[WL_QUEUE];
    uint q_head = 0, q_count = 0;
    uint32_t last_due = 0;

    slot_pos_t now = { -1, 0, 0 };
    slot_win_t win = { 0, 0, 0, 0 };
    int32_t  cur = -2;
    uint32_t rng = 0x9e3779b9u ^ (NODE_ADDRESS * 0x85ebca6bu);

    uint32_t resp_tpl = 0;
    uint     resp_shift = 0;

    uint32_t rx = 0, gaps = 0, lastseq = 0, answered = 0, dropped = 0;
    uint32_t wait_sum = 0, wait_max = 0, queue_max = 0, stray = 0;
    uint32_t stray_req = 0;
    int32_t  firstseq = -1;
    int32_t  first_err = -1;

    printf("Lastbetrieb: %u Slots, Bearbeitungszeit 0..%u us, "
           "Einspeise-SM %u, Kennung %x.\n",
           (unsigned) WL_SLOTS, (unsigned) WL_DELAY_MAX_US,
           input_count, (unsigned) NODE_ADDRESS);

    multicore_launch_core1(kern1);

    while (true) {
        const uint64_t t   = time_us_64();
        const uint32_t t32 = (uint32_t) t;

        if (t >= win.end) {
            if (cur >= 0) {
                const bericht_t b = {
                    .slot      = now.slot,
                    .pass      = now.pass,
                    .rx        = rx,
                    .gaps      = gaps,
                    .first     = firstseq,
                    .answered  = answered,
                    .dropped   = dropped,
                    .open      = q_count,
                    .wait_sum  = wait_sum,
                    .wait_max  = wait_max,
                    .queue_max = queue_max,
                    .stray     = stray,
                    .stray_req = stray_req,
                    .first_err = first_err,
                    .word      = diag_word,
                    .pc_err    = diag_pc_err,
                    .pc_end    = knoten_pcs(),
                };
                BERICHT_ABLEGEN(bericht, bericht_nr, b);
            }

            slot_pos(t, WL_SLOTS, &now);

            knoten_rearm();

            cur = now.global;
            q_head = 0; q_count = 0; last_due = t32;
            rx = 0; gaps = 0; lastseq = 0; answered = 0; dropped = 0;
            wait_sum = 0; wait_max = 0; queue_max = 0; stray = 0;
            stray_req = 0; firstseq = -1; first_err = -1;
            diag_word = 0; diag_pc_err = 0;

            if (cur >= 0) {
                uint8_t dims[4];
                const uint k = wl_response_dims(
                    wl_strategy(now.slot), NODE_ADDRESS, dims);

                resp_tpl = wl_template(NODE_ADDRESS, dims, k, false,
                                       &resp_shift);
            }

            slot_window(0, now.global, &win);
            continue;
        }

        /* 1. Anfragen abholen. */
        uint32_t word;

        while (knoten_empfangen(&word)) {
            const uint32_t payload = word & ((1u << PAYLOAD_BITS) - 1u);

            if (cur < 0 ||
                (payload >> 20) != (uint32_t) NODE_ADDRESS ||
                (payload & WL_KIND_REQ) == 0u) {
                stray++;
                /* Intakte Anfrage, nur fuer jemand anderen? */
                if (payload & WL_KIND_REQ) {
                    stray_req |= 1u << (payload >> 20);
                }
                if (first_err < 0) {
                    first_err   = (int32_t) (t32 - win.begin32);
                    diag_word   = word;
                    diag_pc_err = knoten_pcs();
                }
                continue;
            }

            const uint32_t seq = payload & WL_SEQ_MASK;

            if (firstseq < 0) {
                firstseq = (int32_t) seq;
            } else if (seq != ((lastseq + 1u) & WL_SEQ_MASK)) {
                gaps++;
                if (first_err < 0) {
                    first_err = (int32_t) (t32 - win.begin32);
                }
            }
            lastseq = seq;
            rx++;

            if (q_count == WL_QUEUE) {
                dropped++;
                continue;
            }

            /*
             * Faellig nach zufaelliger Bearbeitungszeit -- aber nie
             * vor der Vorgaengerin. Die Reihenfolge bleibt so
             * erhalten, und die Senke kann streng pruefen.
             */
            uint32_t due = t32 + wl_below(wl_rand(&rng),
                                          WL_DELAY_MAX_US + 1u);

            if ((int32_t) (due - last_due) < 0) {
                due = last_due;
            }
            last_due = due;

            const uint tail = (q_head + q_count) & (WL_QUEUE - 1u);

            q_due[tail] = due;
            q_seq[tail] = seq;
            q_count++;

            if (q_count > queue_max) {
                queue_max = q_count;
            }
        }

        /* 2. Faellige Antwort einspeisen. */
        if (q_count &&
            (int32_t) (t32 - q_due[q_head]) >= 0 &&
            !knoten_einspeisen_voll()) {

            knoten_einspeisen(resp_tpl |
                              (wl_response_payload(NODE_ADDRESS,
                                                   q_seq[q_head])
                               << resp_shift));

            const uint32_t w = t32 - q_due[q_head];

            wait_sum += w;
            if (w > wait_max) {
                wait_max = w;
            }

            answered++;
            q_head = (q_head + 1u) & (WL_QUEUE - 1u);
            q_count--;
        }
    }
}
