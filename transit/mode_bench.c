#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "bench.h"
#include "report.h"
#include "node_hw.h"

/**
 * @file transit/mode_bench.c
 * @brief Single-path benchmark, transit node: sender, receiver or pass-through.
 *
 * ============================================================
 * Single-path benchmark -- transit node
 * ============================================================
 *
 * Every transit node has exactly one of three roles in every slot,
 * and it derives that role from its clock alone:
 *
 *   sender        the path starts here -- inject as fast as
 *                 possible
 *   receiver      the path ends here -- count locally delivered
 *                 packets and check them for gaps
 *   pass-through  neither. If it lies on the route, the PIO works
 *                 without the CPU; if it lies off the route,
 *                 NOTHING may arrive at it.
 *
 * The third case is the most valuable: a node that gets foreign
 * traffic delivered reports it as BENCHSTRAY together with the sender
 * marker.
 */

/**
 * @brief Receive counters of a slot.
 */
typedef struct {
    uint32_t rx;                  /**< packets delivered or received */
    uint32_t maxseq;              /**< largest number seen */
    uint32_t gaps;                /**< sequence gaps */
    uint32_t lastseq;             /**< last number seen */
    uint32_t stray;               /**< packets delivered here by mistake */
    uint32_t stray_mask;          /**< markers of the stray packets as a bit mask */
    /**
     * The FIRST sequence number seen. It separates two kinds of loss
     * that look the same in a plain number: if it is 0, the stream
     * started without a gap and whatever is missing was lost on the
     * way. If it is something else, the receiver missed the start of
     * the slot -- a synchronisation problem, not a transmission one.
     */
    int32_t  firstseq;            /**< -1 = nothing seen yet */
    bool     first;               /**< no packet seen yet? */
} rx_count_t;

/**
 * @brief Slot report of the transit node, from core 0 to core 1.
 */
typedef struct {
    uint16_t   slot;              /**< slot in the pass */
    uint16_t   pass;              /**< pass since the reset */
    uint8_t    role;              /**< 1 sender, 2 receiver, 0 pass-through */
    rx_count_t rx;                /**< receive counters of the slot */
    uint32_t   sent;              /**< packets sent */
    uint32_t   full;              /**< how often the injector FIFO was full */
    uint32_t   loops;             /**< iterations of the send loop */
} report_t;

static report_t          report;      /**< storage of the latest slot report */
static volatile uint32_t report_seq;  /**< number of the latest report */

/**
 * @brief Core 1: print slot reports (BENCHTX, BENCH, BENCHSTRAY).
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
            bench_path_t p;
            char path_s[32], from_s[8], to_s[8];

            bench_path_at(r.slot, &p);
            bench_path_str(&p, path_s);
            addr_str(p.start, from_s);
            addr_str(p.target, to_s);

            if (r.role == 1u) {
                printf("BENCHTX slot=%u pass=%u from=%s to=%s "
                       "path=%s hops=%u sent=%lu full=%lu "
                       "loops=%lu\n",
                       (unsigned) r.slot, (unsigned) r.pass,
                       from_s, to_s, path_s, (unsigned) p.hops,
                       (unsigned long) r.sent,
                       (unsigned long) r.full,
                       (unsigned long) r.loops);
            } else if (r.role == 2u) {
                /*
                 * sent follows from the largest counter seen -- the
                 * sender starts at zero in every slot. So the loss is
                 * known without any coordination between both sides.
                 */
                printf("BENCH slot=%u pass=%u from=%s to=%s "
                       "path=%s hops=%u received=%lu sent=%lu "
                       "gaps=%lu first=%ld\n",
                       (unsigned) r.slot, (unsigned) r.pass,
                       from_s, to_s, path_s, (unsigned) p.hops,
                       (unsigned long) r.rx.rx,
                       (unsigned long) (r.rx.rx ? r.rx.maxseq + 1u : 0u),
                       (unsigned long) r.rx.gaps,
                       (long) r.rx.firstseq);
            }

            if (r.rx.stray) {
                printf("BENCHSTRAY slot=%u node=%s path=%s n=%lu "
                       "markers=%04lx\n",
                       (unsigned) r.slot, here, path_s,
                       (unsigned long) r.rx.stray,
                       (unsigned long) r.rx.stray_mask);
            }
        }

        tight_loop_contents();
    }
}

/**
 * @brief Fetch locally delivered packets and sort them in.
 *
 * @param p     Path of the slot.
 * @param is_rx Is this node the target of the path?
 * @param shift Bit position of the payload (bench_payload_shift()).
 * @param s     Counters of the slot.
 */
static void drain(
    const bench_path_t *p, bool is_rx, uint shift, rx_count_t *s
) {
    uint32_t word;

    while (node_receive(&word)) {
        const uint32_t payload =
            (word >> shift) & ((1u << PAYLOAD_BITS) - 1u);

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

void mode_run(void)
{
    static const rx_count_t empty = { 0, 0, 0, 0, 0, 0, -1, true };

    bench_path_t path = { 0 };
    slot_pos_t   now  = { -1, 0, 0 };
    slot_win_t   win  = { 0, 0, 0, 0 };
    rx_count_t   st   = empty;

    bool    is_tx = false;
    bool    is_rx = false;
    uint    shift = 0;
    int32_t cur   = -2;

    uint32_t seq = 0, full = 0, loops = 0;

    printf("Single-path benchmark: %u paths (self-check %u), "
           "slot %u ms.\n",
           (unsigned) BENCH_PATHS, bench_count(), (unsigned) SLOT_MS);
    printf("Injector SM %u, marker of this node %x.\n",
           input_count, (unsigned) NODE_ADDRESS);

    multicore_launch_core1(core1_main);

    while (true) {
        const uint64_t t = time_us_64();

        if (t >= win.end) {
            /*
             * Drain first, then account: whatever is still in the FIFO
             * now belongs to the slot that just ENDED.
             */
            drain(&path, is_rx, shift, &st);

            if (cur >= 0 && (is_tx || is_rx || st.stray)) {
                const report_t r = {
                    .slot  = now.slot,
                    .pass  = now.pass,
                    .role  = is_tx ? 1u : (is_rx ? 2u : 0u),
                    .rx    = st,
                    .sent  = seq,
                    .full  = full,
                    .loops = loops,
                };
                REPORT_PUBLISH(report, report_seq, r);
            }

            slot_pos(t, BENCH_PATHS, &now);

            if (slot_rearm_due(cur)) {
                node_rearm();
            }

            cur   = now.global;
            seq   = 0;
            full  = 0;
            loops = 0;
            st    = empty;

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

            if (node_inject_full()) {
                full++;
            } else {
                node_inject(bench_build(&path,
                                        bench_payload(NODE_ADDRESS,
                                                      seq)));
                seq++;
            }
        }

        drain(&path, is_rx, shift, &st);
    }
}
