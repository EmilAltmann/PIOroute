#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "report.h"
#include "node_hw.h"
#include "fault.h"
#include "cpuload.h"
#include "cycles.h"

#if CYCLES
#include "hardware/regs/addressmap.h"
#include "hardware/regs/xip.h"

/** XIP cache counters (both cores and DMA); writing clears them. */
#define XIP_CTR(offset) (*(io_rw_32 *) (XIP_CTRL_BASE + (offset)))
#endif

/**
 * @file transit/mode_workload.c
 * @brief Workload, transit node: accept requests, respond after a random time.
 *
 * ============================================================
 * Workload -- transit node as the server
 * ============================================================
 *
 * Core 0 does three things in turn, none of them blocking:
 *
 *   1. fetch locally delivered requests and put them into the queue
 *      with a random due time
 *   2. inject the oldest due response, if the injector has room
 *   3. account and rearm at the slot boundary
 *
 * With CUBE_FAULT the injecting node in addition gives its output
 * strobe an extra pulse in the middle of every FAULT_EVERY-th slot
 * (fault.h).
 *
 * Meanwhile the PIO forwards whatever only passes through -- without
 * the CPU. That is exactly where the competition arises: the injector
 * only gets the internal link when the token comes by, and has to
 * share it with the input stages.
 *
 * "wait" is the time from a response being due to its handover to the
 * injector. With an empty network it stays close to zero; if it grows,
 * the network is congested behind this node.
 *
 * With CUBE_CYCLES_PASS (cycles.h) every pass of the loop is timed as a
 * whole and booked by its kind: words fetched (0, 1, 2 or more) times
 * the state of the oldest response (queue empty, waiting, due but the
 * injector full, injected) -- see pass_kind().
 */

#if CYCLES_PASS
#define PASS_KINDS 12u                /**< 3 word counts x 4 queue states, see pass_kind() */

/**
 * @brief Kind of a pass of the main loop (CUBE_CYCLES_PASS).
 *
 * @param words    Words net_receive() delivered in this pass.
 * @param queued   The queue held a response at the inject step.
 * @param due      The oldest response was due.
 * @param injected It was injected (the injector had room).
 * @return 4 * min(words, 2) + (0 queue empty, 1 waiting, not due,
 *         2 due but the injector full, 3 injected).
 */
static inline uint pass_kind(uint words, bool queued, bool due, bool injected)
{
    return 4u * (words < 2u ? words : 2u)
           + (!queued ? 0u : !due ? 1u : injected ? 3u : 2u);
}

/**
 * @brief Passes of the main loop by kind (pass_kind()).
 */
typedef struct {
    cycles_op_t k[PASS_KINDS];        /**< count and cycles per kind */
} pass_ops_t;
#endif

/**
 * @brief Slot report of the transit node, from core 0 to core 1.
 */
typedef struct {
    uint16_t slot;                /**< slot in the pass */
    uint16_t pass;                /**< pass since the reset */
    uint32_t rx;                  /**< requests received */
    uint32_t gaps;                /**< sequence gaps */
    int32_t  first;               /**< first number seen, -1 = none */
    uint32_t answered;            /**< requests answered */
    uint32_t dropped;             /**< requests dropped (queue full) */
    uint32_t open;                /**< requests unanswered at the end of the slot */
    uint32_t wait_sum;            /**< sum of the waiting times in us */
    uint32_t wait_max;            /**< longest waiting time in us */
    uint32_t queue_max;           /**< longest queue */
    uint32_t stray;               /**< packets delivered here by mistake */
    uint32_t stray_req;           /**< bit mask: foreign targets */
    int32_t  first_err;           /**< us from slot start, -1 = none */
    /**
     * Snapshots for debugging: the raw word of the first stray packet,
     * the program counters of all state machines at that moment -- and
     * once more at the end of the slot, when the network should be
     * empty. If an input stage sits in the middle of a packet there
     * (PC 5), it lost a strobe and is waiting for one that never
     * comes.
     */
    uint32_t word;
    uint32_t pc_err;              /**< program counters at the first error (net_diag()) */
    uint32_t pc_end;              /**< program counters at the end of the slot (net_diag()) */
#if CPULOAD
    cpuload_counts_t load;        /**< main loop passes per window (cpuload.h) */
#endif
#if CYCLES
    cycles_irq_t irq;             /**< interrupts of core 0 in this slot (cycles.h) */
    cycles_op_t  rx_hit;          /**< net_receive() with a word */
    cycles_op_t  rx_miss;         /**< net_receive() without one */
    cycles_op_t  inject;          /**< net_inject() */
    net_words_t  words;           /**< words the transport handled itself */
    uint32_t     us;              /**< length of the accounted stretch in us */
    uint32_t     wrapped;         /**< IRQs that go through the shim */
    uint32_t     xip_acc;         /**< XIP cache accesses, both cores */
    uint32_t     xip_hit;         /**< of which hits */
#endif
#if CYCLES_PASS
    pass_ops_t   passes;          /**< passes of the main loop by kind */
    uint32_t     pass_words;      /**< words in passes with 2 or more */
    cycles_op_t  bnd;             /**< slot boundary passes */
#endif
#if FAULT_HERE
    uint32_t faults;              /**< extra strobe pulses given in this slot (fault.h) */
    uint32_t fault_sel;           /**< SELECT lines at the pulse, 0 = no packet under way */
    uint32_t fault_ready;         /**< 1: the selected receiver was waiting for a strobe */
#endif
} report_t;

static report_t          report;      /**< storage of the latest slot report */
static volatile uint32_t report_seq;  /**< number of the latest report */

#if CYCLES
static cycles_op_t cyc_rx_hit;        /**< net_receive() with a word, this slot */
static cycles_op_t cyc_rx_miss;       /**< net_receive() without one, this slot */
static cycles_op_t cyc_inject;        /**< net_inject(), this slot */
#endif
#if CYCLES_PASS
static pass_ops_t  cyc_pass;          /**< passes of the main loop by kind, this slot */
static uint32_t    cyc_pass_words;    /**< words fetched in passes with 2 or more */
static cycles_op_t cyc_bnd;           /**< passes at the slot boundary (report, rearm) */
#endif

/**
 * @brief net_receive(), timed with CUBE_CYCLES (cycles.h).
 *
 * Not timed with CUBE_CYCLES_PASS: the pass around it is.
 *
 * @param word Destination.
 * @return As net_receive().
 */
static inline bool receive(uint32_t *word)
{
#if CYCLES && !CYCLES_PASS
    const cycles_mark_t m = cycles_start();
    const bool got = net_receive(word);

    cycles_op_end(got ? &cyc_rx_hit : &cyc_rx_miss, m);
    return got;
#else
    return net_receive(word);
#endif
}

/**
 * @brief net_inject(), timed with CUBE_CYCLES (cycles.h).
 *
 * Not timed with CUBE_CYCLES_PASS: the pass around it is.
 *
 * @param word As net_inject().
 */
static inline void inject(uint32_t word)
{
#if CYCLES && !CYCLES_PASS
    const cycles_mark_t m = cycles_start();

    net_inject(word);
    cycles_op_end(&cyc_inject, m);
#else
    net_inject(word);
#endif
}

/**
 * @brief Core 1: print slot reports.
 */
static void core1_main(void)
{
    uint32_t seen    = 0;
    uint32_t reports = 0;
    char here[8];

    addr_str(NODE_ADDRESS, here);

    while (true) {
        if (REPORT_NEW(report_seq, seen)) {
            version_report(&reports, here);

            const report_t r = report;

            printf("WLNODE slot=%u pass=%u node=%s route=%s "
                   "offered=%lu requests=%lu gaps=%lu first=%ld "
                   "responses=%lu dropped=%lu open=%lu "
                   "wait_mean=%lu wait_max=%lu queue_max=%lu "
                   "stray=%lu stray_targets=%04lx first_error_us=%ld "
                   "word=%08lx pc_error=%08lx pc_end=%08lx",
                   (unsigned) r.slot, (unsigned) r.pass, here,
                   wl_strategy_name(wl_strategy(r.slot)),
                   (unsigned long) wl_rate(wl_level(r.slot)),
                   (unsigned long) r.rx,
                   (unsigned long) r.gaps,
                   (long) r.first,
                   (unsigned long) r.answered,
                   (unsigned long) r.dropped,
                   (unsigned long) r.open,
                   (unsigned long) (r.answered ? r.wait_sum / r.answered
                                               : 0u),
                   (unsigned long) r.wait_max,
                   (unsigned long) r.queue_max,
                   (unsigned long) r.stray,
                   (unsigned long) r.stray_req,
                   (long) r.first_err,
                   (unsigned long) r.word,
                   (unsigned long) r.pc_err,
                   (unsigned long) r.pc_end);
#if CPULOAD
            printf(CPULOAD_FMT, CPULOAD_ARGS(r.load));
#endif
#if CYCLES
            printf(CYCLES_CAL_FMT " cyc_us=%lu cyc_wrapped=%08lx"
                   " cyc_rx=%lu,%lu cyc_miss=%lu,%lu cyc_inj=%lu,%lu",
                   CYCLES_CAL_ARGS(cycles_cal),
                   (unsigned long) r.us, (unsigned long) r.wrapped,
                   (unsigned long) r.rx_hit.n, (unsigned long) r.rx_hit.cyc,
                   (unsigned long) r.rx_miss.n, (unsigned long) r.rx_miss.cyc,
                   (unsigned long) r.inject.n, (unsigned long) r.inject.cyc);
            cycles_print_irq(&r.irq);
            printf(" xip_acc=%lu xip_hit=%lu",
                   (unsigned long) r.xip_acc, (unsigned long) r.xip_hit);
            if (r.words.fwd == NET_WORDS_UNKNOWN) {
                printf(" net_fwd=- net_local=-");
            } else {
                printf(" net_fwd=%lu net_local=%lu",
                       (unsigned long) r.words.fwd,
                       (unsigned long) r.words.local);
            }
#endif
#if CYCLES_PASS
            printf(" cyc_pass=");
            for (uint k = 0; k < PASS_KINDS; ++k) {
                printf("%s%lu,%lu", k ? ";" : "",
                       (unsigned long) r.passes.k[k].n,
                       (unsigned long) r.passes.k[k].cyc);
            }
            printf(" cyc_pass_w=%lu cyc_bnd=%lu,%lu",
                   (unsigned long) r.pass_words,
                   (unsigned long) r.bnd.n, (unsigned long) r.bnd.cyc);
#endif
#if FAULT_HERE
            printf(" fault=%lu fault_sel=%lx fault_ready=%lu",
                   (unsigned long) r.faults, (unsigned long) r.fault_sel,
                   (unsigned long) r.fault_ready);
#endif
            printf("\n");
        }

        tight_loop_contents();
    }
}

void mode_run(void)
{
    uint32_t diag_word = 0, diag_pc_err = 0;

    /* Queue of open requests: due time and number. */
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

#if FAULT_HERE
    bool     fault_pending = false;
    uint64_t fault_at = 0;
    uint32_t faults = 0, fault_sel = 0, fault_ready = 0;
#endif

    printf("Workload: %u slots, processing time 0..%u us, "
           "injector SM %u, marker %x.\n",
           (unsigned) WL_SLOTS, (unsigned) WL_DELAY_MAX_US,
           input_count, (unsigned) NODE_ADDRESS);

#if FAULT_HERE
    fault_init();
#endif

#if CPULOAD
    cpuload_t meter;

    cpuload_init(&meter);
#endif

#if CYCLES
    /* After net_init(): every handler is in place. */
    uint32_t cyc_wrapped = cycles_init();
    uint64_t cyc_t0 = time_us_64();

    (void) net_words_take();
#endif

    multicore_launch_core1(core1_main);

    while (true) {
#if CYCLES_PASS
        const cycles_mark_t pass_mark = cycles_start();
#endif
        const uint64_t t   = time_us_64();
        const uint32_t t32 = (uint32_t) t;

#if CPULOAD
        cpuload_tick(&meter, t);
#endif

        if (t >= win.end) {
#if CPULOAD
            const cpuload_counts_t load = cpuload_stop(&meter);
#endif
#if CYCLES
            cycles_irq_t cyc_irq;

            cycles_take(&cyc_irq);
            const net_words_t cyc_words = net_words_take();
            const cycles_op_t cyc_hit  = cyc_rx_hit;
            const cycles_op_t cyc_miss = cyc_rx_miss;
            const cycles_op_t cyc_inj  = cyc_inject;
            const uint32_t    cyc_us   = (uint32_t) (t - cyc_t0);
            const uint32_t    xip_acc  = XIP_CTR(XIP_CTR_ACC_OFFSET);
            const uint32_t    xip_hit  = XIP_CTR(XIP_CTR_HIT_OFFSET);

            XIP_CTR(XIP_CTR_ACC_OFFSET) = 0;
            XIP_CTR(XIP_CTR_HIT_OFFSET) = 0;

            cyc_rx_hit = cyc_rx_miss = cyc_inject = (cycles_op_t) { 0, 0 };
            cyc_t0 = t;
#endif
#if CYCLES_PASS
            const pass_ops_t  cyc_p   = cyc_pass;
            const uint32_t    cyc_pw  = cyc_pass_words;
            const cycles_op_t cyc_b   = cyc_bnd;

            cyc_pass = (pass_ops_t) { 0 };
            cyc_pass_words = 0;
            cyc_bnd = (cycles_op_t) { 0, 0 };
#endif
            if (cur >= 0) {
                const report_t r = {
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
                    .pc_end    = net_diag(),
#if CPULOAD
                    .load      = load,
#endif
#if CYCLES
                    .irq       = cyc_irq,
                    .rx_hit    = cyc_hit,
                    .rx_miss   = cyc_miss,
                    .inject    = cyc_inj,
                    .words     = cyc_words,
                    .us        = cyc_us,
                    .wrapped   = cyc_wrapped,
                    .xip_acc   = xip_acc,
                    .xip_hit   = xip_hit,
#endif
#if CYCLES_PASS
                    .passes    = cyc_p,
                    .pass_words = cyc_pw,
                    .bnd       = cyc_b,
#endif
#if FAULT_HERE
                    .faults    = faults,
                    .fault_sel = fault_sel,
                    .fault_ready = fault_ready,
#endif
                };
                REPORT_PUBLISH(report, report_seq, r);
            }

            slot_pos(t, WL_SLOTS, &now);

            if (slot_rearm_due(cur)) {
                net_rearm();
            }
#if CYCLES
            cyc_wrapped = cycles_wrap();
#endif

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

#if CPULOAD
            cpuload_start(&meter, &win);
#endif

#if FAULT_HERE
            faults = 0; fault_sel = 0; fault_ready = 0;
            fault_pending = fault_due(cur);
            fault_at = fault_time(&win);
#endif
#if CYCLES_PASS
            cycles_op_end(&cyc_bnd, pass_mark);
#endif
            continue;
        }

#if FAULT_HERE
        /* Deliberate framing fault (fault.h). */
        if (fault_pending && t >= fault_at) {
            const fault_result_t f =
                fault_try(t >= fault_at + FAULT_WAIT_US);

            if (f.done) {
                fault_sel   = f.sel;
                fault_ready = f.ready;
                faults++;
                fault_pending = false;
            }
        }
#endif

        /* 1. Fetch requests. */
        uint32_t word;
#if CYCLES_PASS
        uint pass_words = 0;
#endif

        while (receive(&word)) {
#if CYCLES_PASS
            pass_words++;
#endif
            const uint32_t payload = word & ((1u << PAYLOAD_BITS) - 1u);

            if (cur < 0 ||
                (payload >> 20) != (uint32_t) NODE_ADDRESS ||
                (payload & WL_KIND_REQ) == 0u) {
                stray++;
                /* Intact request, just for somebody else? */
                if (payload & WL_KIND_REQ) {
                    stray_req |= 1u << (payload >> 20);
                }
                if (first_err < 0) {
                    first_err   = (int32_t) (t32 - win.begin32);
                    diag_word   = word;
                    diag_pc_err = net_diag();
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
             * Due after a random processing time -- but never before
             * its predecessor. The order is thus preserved, and the
             * sink can check strictly.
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

        /* 2. Inject a due response. */
        const bool due = q_count && (int32_t) (t32 - q_due[q_head]) >= 0;
#if CYCLES_PASS
        const bool queued = q_count != 0u;
        bool injected = false;
#endif

        if (due && !net_inject_full()) {
#if CYCLES_PASS
            injected = true;
#endif

            inject(resp_tpl |
                   (wl_response_payload(NODE_ADDRESS, q_seq[q_head])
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

#if CYCLES_PASS
        if (pass_words >= 2u) {
            cyc_pass_words += pass_words;
        }
        cycles_op_end(&cyc_pass.k[pass_kind(pass_words, queued, due, injected)],
                      pass_mark);
#endif
    }
}
