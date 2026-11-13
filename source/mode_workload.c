#include <stdio.h>
#include <math.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "report.h"
#include "source_hw.h"
#include "cpuload.h"

/**
 * @file source/mode_workload.c
 * @brief Workload, source side: requests with Poisson spacing to random targets.
 *
 * ============================================================
 * Workload -- source as the client
 * ============================================================
 *
 * Generates requests to randomly chosen transit nodes, with Poisson
 * distributed spacing around the offered load of the slot.
 *
 * If the send FIFO of the required link is full, the source waits --
 * with all following requests as well. This is intentional: a client
 * stuck on a congested server slows down. The difference between the
 * offered and the actually sent rate is thus a measurement in itself.
 */

/**
 * @brief Slot report of the source, from core 0 to core 1.
 */
typedef struct {
    uint16_t slot;                /**< slot in the pass */
    uint16_t pass;                /**< pass since the reset */
    uint32_t sent;                /**< packets sent */
    uint32_t full;                /**< how often the send FIFO was full */
    uint32_t late_us;             /**< largest backlog behind the schedule */
    uint32_t target[16];          /**< requests per target */
#if CPULOAD
    cpuload_counts_t load;        /**< main loop passes per window (cpuload.h) */
#endif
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
            printf("=== Workload restarted (reset %lu) ===\n",
                   (unsigned long) resets);
        }

        if (REPORT_NEW(report_seq, seen)) {
            version_report(&reports, "0000");

            const report_t r = report;

            printf("WLTX slot=%u pass=%u rot=%u target_mask=%04x route=%s offered=%lu "
                   "sent=%lu full=%lu backlog_us=%lu targets=",
                   (unsigned) r.slot, (unsigned) r.pass, (unsigned) WL_ROT,
                   (unsigned) WL_TARGET_MASK,
                   wl_strategy_name(wl_strategy(r.slot)),
                   (unsigned long) wl_rate[wl_level(r.slot)],
                   (unsigned long) r.sent,
                   (unsigned long) r.full,
                   (unsigned long) r.late_us);

            for (uint x = 1; x < 15u; ++x) {
                printf("%s%lu", x > 1u ? "," : "",
                       (unsigned long) r.target[x]);
            }
#if CPULOAD
            printf(CPULOAD_FMT, CPULOAD_ARGS(r.load));
#endif
            printf("\n");
        }

        source_console();
        tight_loop_contents();
    }
}

/** Exponential distribution as a table, Q8 (256 = mean 1). */
static uint16_t wl_exp_q8[256];

/**
 * @brief Fill the table of the exponential distribution (once at startup).
 *
 * Exponential distribution as a table, Q8 (256 = mean 1). logf costs
 * a few microseconds on the M0+ without an FPU -- at 250 000 requests
 * per second there are four per request. Computed once at startup, it
 * is a table lookup.
 */
static void wl_init_exp(void)
{
    for (uint i = 0; i < 256u; ++i) {
        const float u = ((float) i + 0.5f) / 256.0f;
        wl_exp_q8[i] = (uint16_t) (-logf(u) * 256.0f + 0.5f);
    }
}

void mode_run(void)
{
    /* Per target: template, position of the payload, first link. */
    uint32_t tpl[16];
    uint     pshift[16];
    uint     first_dim[16];
    uint32_t seq[16];

    slot_pos_t now;
    slot_win_t win;
    report_t   st = { 0 };
    int32_t    cur = -2;
    uint32_t   rng = 0x2545f491u;

    uint32_t rate = 0;
    uint64_t interval_q8 = 0;
    uint64_t next_q8 = 0;
    uint64_t late_max = 0;

    bool     pending = false;
    uint     target = 1;

    /* Permitted targets (WL_TARGET_MASK). */
    uint8_t  targets[14];
    uint     ntargets = 0;

    for (uint x = 1; x < 15u; ++x) {
        if ((WL_TARGET_MASK >> x) & 1u) {
            targets[ntargets++] = (uint8_t) x;
        }
    }

    wl_init_exp();

    printf("\n");
    printf("=== Workload: request -> response ===\n");
    printf("%u slots = %u load levels x %u routing strategies, "
           "slot %u ms, one pass %u s.\n",
           (unsigned) WL_SLOTS, (unsigned) WL_LEVELS,
           (unsigned) WL_STRATEGIES, (unsigned) SLOT_MS,
           (unsigned) (WL_SLOTS * SLOT_MS / 1000u));
    printf("Targets %04x, e-cube only: %u, rotation %u.\n",
           (unsigned) WL_TARGET_MASK, (unsigned) WL_ECUBE_ONLY,
           (unsigned) WL_ROT);
    printf("Processing time per node 0..%u us. "
           "'r' resets the cube.\n",
           (unsigned) WL_DELAY_MAX_US);

    uint64_t t0 = source_reset();
    slot_window(t0, -1, &win);

#if CPULOAD
    cpuload_t meter;

    cpuload_init(&meter);
#endif

    multicore_launch_core1(core1_main);

    while (true) {
        const uint64_t t = time_us_64();

#if CPULOAD
        cpuload_tick(&meter, t);
#endif

        if (t >= win.end || source_reset_requested) {
#if CPULOAD
            st.load = cpuload_stop(&meter);
#endif
            if (source_take_reset_request()) {
                t0  = source_reset();
                cur = -2;
            }

            if (cur >= 0) {
                st.late_us = (uint32_t) (late_max >> 8);
                REPORT_PUBLISH(report, report_seq, st);
            }

            slot_pos(time_us_64() - t0, WL_SLOTS, &now);

            if (slot_rearm_due(cur)) {
                net_rearm();
            }

            cur      = now.global;
            st       = (report_t) { .slot = now.slot, .pass = now.pass };
            late_max = 0;
            pending  = false;

            for (uint x = 0; x < 16u; ++x) {
                seq[x] = 0;
            }

            slot_window(t0, now.global, &win);

#if CPULOAD
            cpuload_start(&meter, &win);
#endif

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
            /* Poisson: next point in time from the table. */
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

        if (!net_link_free(dim)) {
            st.full++;
            continue;
        }

        net_send(dim, tpl[target] |
                         (wl_request_payload(target, seq[target])
                          << pshift[target]));

        seq[target]++;
        st.target[target]++;
        st.sent++;
        pending = false;
    }
}
