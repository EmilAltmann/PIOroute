#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "bench.h"
#include "report.h"
#include "source_hw.h"

/**
 * @file source/mode_bench.c
 * @brief Single-path benchmark, source side: sends the paths that start at 0000.
 *
 * ============================================================
 * Single-path benchmark -- source side
 * ============================================================
 *
 * The source is the sender in 64 of the 152 slots: all paths that
 * start at 0000. In the remaining 88 it is silent.
 *
 * It also has a job nobody else can do: it provides the time zero
 * point. When it releases the RUN line, the clocks of all fifteen
 * nodes start, and from then on each of them computes the same
 * schedule -- without a control channel.
 */

/**
 * @brief Slot report of the source, from core 0 to core 1.
 */
typedef struct {
    uint16_t slot;                /**< slot in the pass */
    uint16_t pass;                /**< pass since the reset */
    uint32_t sent;                /**< packets sent */
    uint32_t full;                /**< how often the send FIFO was full */
    uint32_t loops;               /**< iterations of the send loop */
} report_t;

static report_t          report;      /**< storage of the latest slot report */
static volatile uint32_t report_seq;  /**< number of the latest report */

/**
 * @brief Core 1: print slot reports, set restart markers, read the console.
 */
static void core1_main(void)
{
    uint32_t seen    = 0;
    uint32_t reports = 0;
    uint32_t resets  = 0;

    while (true) {
        if (source_resets() != resets) {
            resets  = source_resets();
            reports = 0;
            printf("=== Single-path benchmark restarted "
                   "(reset %lu) ===\n", (unsigned long) resets);
        }

        if (REPORT_NEW(report_seq, seen)) {
            version_report(&reports, "0000");

            const report_t r = report;
            bench_path_t p;
            char path_s[32], from_s[8], to_s[8];

            bench_path_at(r.slot, &p);
            bench_path_str(&p, path_s);
            addr_str(p.start, from_s);
            addr_str(p.target, to_s);

            printf("BENCHTX slot=%u pass=%u from=%s to=%s "
                   "path=%s hops=%u sent=%lu full=%lu loops=%lu\n",
                   (unsigned) r.slot, (unsigned) r.pass,
                   from_s, to_s, path_s, (unsigned) p.hops,
                   (unsigned long) r.sent,
                   (unsigned long) r.full,
                   (unsigned long) r.loops);
        }

        source_console();
        tight_loop_contents();
    }
}

void mode_run(void)
{
    bench_path_t path = { 0 };
    slot_pos_t   now;
    slot_win_t   win;
    report_t     st = { 0 };

    bool    is_tx = false;
    uint    dim   = 0;
    int32_t cur   = -2;

    printf("\n");
    printf("=== Single-path benchmark ===\n");
    printf("%u paths (self-check %u): 24 routes source->sink "
           "and every node-to-node route.\n",
           (unsigned) BENCH_PATHS, bench_count());
    printf("Slot %u ms = %u ms rearm + %u ms send + "
           "%u ms quiet.  One pass: %u s.\n",
           (unsigned) SLOT_MS, (unsigned) SLOT_START_MS,
           (unsigned) SLOT_SEND_MS, (unsigned) SLOT_GUARD_MS,
           (unsigned) (BENCH_PATHS * SLOT_MS / 1000u));
    printf("Lead time after reset: %u ms. Marker = address of the "
           "sender.\n", (unsigned) SLOT_EPOCH_MS);
    printf("'r' resets the cube and starts over.\n");

    uint64_t t0 = source_reset();
    slot_window(t0, -1, &win);

    multicore_launch_core1(core1_main);

    while (true) {
        const uint64_t t = time_us_64();

        if (t >= win.end || source_reset_requested) {
            if (source_take_reset_request()) {
                t0  = source_reset();
                cur = -2;
            }

            /* Publish the result of the slot that just ended. */
            if (cur >= 0 && is_tx) {
                REPORT_PUBLISH(report, report_seq, st);
            }

            slot_pos(time_us_64() - t0, BENCH_PATHS, &now);

            if (slot_rearm_due(cur)) {
                source_rearm();
            }

            cur = now.global;
            st  = (report_t) { .slot = now.slot, .pass = now.pass };

            is_tx = (now.global >= 0) &&
                    bench_path_at(now.slot, &path) &&
                    (path.start == SOURCE_ADDRESS);

            dim = is_tx ? path.dim[0] : 0u;

            slot_window(t0, now.global, &win);
            continue;
        }

        if (!is_tx || !slot_sending(&win, t)) {
            continue;
        }

        st.loops++;

        /*
         * If there is no free slot, the LINK is the bottleneck --
         * exactly what it should be. If full stays at zero, the CPU
         * did not keep up instead, and the measured rate is not that
         * of the network. That is why the value is in the report.
         */
        if (!source_link_free(dim)) {
            st.full++;
            continue;
        }

        source_send(dim, bench_build(&path,
                                     bench_payload(SOURCE_ADDRESS,
                                                   st.sent)));
        st.sent++;
    }
}
