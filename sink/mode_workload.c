#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "report.h"
#include "sink_hw.h"
#include "cpuload.h"

/**
 * @file sink/mode_workload.c
 * @brief Workload, sink: collects the responses of all fourteen nodes.
 *
 * ============================================================
 * Workload -- sink as the collector
 * ============================================================
 *
 * Takes in the responses of all fourteen nodes, mixed on all four
 * inputs. The marker says who a response comes from; the number is
 * that of the original request. Per responder the sequence has to
 * start at zero and be gapless -- then every request to that node
 * also arrived and was answered.
 */

/**
 * @brief Slot report of the sink, from core 0 to core 1.
 */
typedef struct {
    uint16_t slot;                     /**< slot in the pass */
    uint16_t pass;                     /**< pass since the reset */
    uint32_t count[16];                /**< responses per node */
    uint32_t gaps[16];                 /**< sequence gaps per node */
    int32_t  first[16];                /**< first number seen per node, -1 = none */
    uint32_t input[CUBE_DIMENSIONS];   /**< arrivals per input */
    uint32_t stray;                    /**< packets delivered here by mistake */
    uint32_t stray_req;                /**< targets of misdelivered requests as a bit mask */
    int32_t  first_err;                /**< us from slot start to the first error, -1 = none */
#if CPULOAD
    cpuload_counts_t load;             /**< main loop passes per window (cpuload.h) */
#endif
} report_t;

static report_t          report;      /**< storage of the latest slot report */
static volatile uint32_t report_seq;  /**< number of the latest report */

/**
 * @brief Core 1: print slot reports.
 */
static void core1_main(void)
{
    uint32_t seen    = 0;
    uint32_t reports = 0;

    while (true) {
        if (REPORT_NEW(report_seq, seen)) {
            version_report(&reports, "1111");

            const report_t r = report;
            uint32_t sum = 0;

            for (uint x = 1; x < 15u; ++x) {
                sum += r.count[x];
            }

            printf("WLRX slot=%u pass=%u route=%s offered=%lu "
                   "total=%lu stray=%lu inputs=%lu,%lu,%lu,%lu",
                   (unsigned) r.slot, (unsigned) r.pass,
                   wl_strategy_name(wl_strategy(r.slot)),
                   (unsigned long) wl_rate[wl_level(r.slot)],
                   (unsigned long) sum,
                   (unsigned long) r.stray,
                   (unsigned long) r.input[0],
                   (unsigned long) r.input[1],
                   (unsigned long) r.input[2],
                   (unsigned long) r.input[3]);

            printf(" responses=");
            for (uint x = 1; x < 15u; ++x) {
                printf("%s%lu", x > 1u ? "," : "",
                       (unsigned long) r.count[x]);
            }
            printf(" gaps=");
            for (uint x = 1; x < 15u; ++x) {
                printf("%s%lu", x > 1u ? "," : "",
                       (unsigned long) r.gaps[x]);
            }
            printf(" stray_targets=%04lx first_error_us=%ld",
                   (unsigned long) r.stray_req,
                   (long) r.first_err);
            printf(" first=");
            for (uint x = 1; x < 15u; ++x) {
                printf("%s%ld", x > 1u ? "," : "",
                       (long) r.first[x]);
            }
#if CPULOAD
            printf(CPULOAD_FMT, CPULOAD_ARGS(r.load));
#endif
            printf("\n");
        }

        tight_loop_contents();
    }
}

void mode_run(void)
{
    /* Counters of the running slot; at the end of the slot they become the report. */
    report_t   st;
    uint32_t   last[16];
    slot_pos_t now = { -1, 0, 0 };
    slot_win_t win = { 0, 0, 0, 0 };
    int32_t    cur = -2;

    st = (report_t) { .first_err = -1 };
    for (uint x = 0; x < 16u; ++x) {
        st.first[x] = -1;
        last[x] = 0;
    }

    printf("Workload: %u slots, collector for 14 nodes.\n",
           (unsigned) WL_SLOTS);

#if CPULOAD
    cpuload_t meter;

    cpuload_init(&meter);
#endif

    multicore_launch_core1(core1_main);

    while (true) {
        const uint64_t t = time_us_64();
        const bool boundary = (t >= win.end);

#if CPULOAD
        cpuload_tick(&meter, t);
#endif

        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            uint32_t value;

            while (net_receive(d, &value)) {
                /*
                 * Compact packets: the payload sits at bit 0 for EVERY
                 * sender, regardless of its distance.
                 */
                const uint32_t payload =
                    value & ((1u << PAYLOAD_BITS) - 1u);

                const uint x = (payload >> 20) & 0xfu;

                if (cur < 0 || x == 0u || x == 15u ||
                    (payload & WL_KIND_REQ)) {
                    st.stray++;
                    if (payload & WL_KIND_REQ) {
                        st.stray_req |= 1u << x;
                    }
                    if (st.first_err < 0) {
                        st.first_err = (int32_t) ((uint32_t) t - win.begin32);
                    }
                    continue;
                }

                const uint32_t seq = payload & WL_SEQ_MASK;

                if (st.first[x] < 0) {
                    st.first[x] = (int32_t) seq;
                } else if (seq != ((last[x] + 1u) & WL_SEQ_MASK)) {
                    st.gaps[x]++;
                    if (st.first_err < 0) {
                        st.first_err = (int32_t) ((uint32_t) t - win.begin32);
                    }
                }

                last[x] = seq;
                st.count[x]++;
                st.input[d]++;
            }
        }

        if (!boundary) {
            continue;
        }

#if CPULOAD
        st.load = cpuload_stop(&meter);
#endif

        if (cur >= 0) {
            st.slot = now.slot;
            st.pass = now.pass;
            REPORT_PUBLISH(report, report_seq, st);
        }

        slot_pos(t, WL_SLOTS, &now);

        if (slot_rearm_due(cur)) {
            net_rearm();
        }

        cur = now.global;

        st = (report_t) { .first_err = -1 };
        for (uint x = 0; x < 16u; ++x) {
            st.first[x] = -1;
            last[x] = 0;
        }

        slot_window(0, now.global, &win);

#if CPULOAD
        cpuload_start(&meter, &win);
#endif
    }
}
