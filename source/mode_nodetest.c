#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "nodetest.h"
#include "report.h"
#include "source_hw.h"

/**
 * @file source/mode_nodetest.c
 * @brief Node test, source side: one feed stream per input of the DUT.
 *
 * ============================================================
 * Node test -- source fires at all inputs of the DUT
 * ============================================================
 *
 * One feed per active input, each on its own source link. The loop
 * serves the feeds in turn and never blocks: if a FIFO is full, the
 * next one gets its turn. So a slow input does not hold up the
 * others, and X really gets load on all inputs at the same time.
 */

/**
 * @brief Slot report of the source, from core 0 to core 1.
 */
typedef struct {
    uint16_t slot;                /**< slot in the pass */
    uint16_t pass;                /**< pass since the reset */
    uint32_t full;                /**< how often a send FIFO was full */
    uint32_t sent[NT_STREAMS];    /**< sent per stream */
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
            printf("=== Node test restarted (reset %lu) ===\n",
                   (unsigned long) resets);
        }

        if (REPORT_NEW(report_seq, seen)) {
            version_report(&reports, "0000");

            const report_t r = report;
            nt_cfg_t c;
            char dut[8], msk[8];

            nt_cfg_at(r.slot, &c);
            addr_str(c.dut, dut);
            addr_str(c.inmask, msk);

            printf("NTTX slot=%u pass=%u dut=%s inputs=%s "
                   "local=%u inject=%u full=%lu s=",
                   (unsigned) r.slot, (unsigned) r.pass,
                   dut, msk, (unsigned) c.local_pct, (unsigned) c.inject,
                   (unsigned long) r.full);

            bool first = true;
            for (uint i = 0; i < NT_STREAMS; ++i) {
                if (r.sent[i]) {
                    printf("%s%u:%lu", first ? "" : ",", i,
                           (unsigned long) r.sent[i]);
                    first = false;
                }
            }
            printf("\n");
        }

        source_console();
        tight_loop_contents();
    }
}

void mode_run(void)
{
    const uint total = nt_slots();

    /* Per feed (at most three). */
    uint     f_in[CUBE_DIMENSIONS];         /* input dimension at X */
    uint     f_link[CUBE_DIMENSIONS];       /* source link */
    uint32_t f_tpl_local[CUBE_DIMENSIONS];
    uint     f_sh_local[CUBE_DIMENSIONS];
    uint32_t f_tpl_fwd[CUBE_DIMENSIONS][CUBE_DIMENSIONS];
    uint     f_acc[CUBE_DIMENSIONS];
    uint     f_rr[CUBE_DIMENSIONS];
    uint     nfeeds = 0;

    uint8_t  outs[CUBE_DIMENSIONS];
    uint     nouts = 0;
    uint     pct = 0;

    uint32_t seq[NT_STREAMS];

    slot_pos_t now;
    slot_win_t win;
    report_t   st = { 0 };
    nt_cfg_t   cfg;
    int32_t    cur = -2;

    printf("\n");
    printf("=== Node test ===\n");
    printf("DUT %s, %u slots per pass (%u s).\n",
           NT_DUT ? "fixed" : "all fourteen in turn",
           total, total * SLOT_MS / 1000u);
    printf("'r' resets the cube.\n");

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

            if (cur >= 0) {
                REPORT_PUBLISH(report, report_seq, st);
            }

            slot_pos(time_us_64() - t0, total, &now);
            if (slot_rearm_due(cur)) {
                source_rearm();
            }

            cur    = now.global;
            st     = (report_t) { .slot = now.slot, .pass = now.pass };
            nfeeds = 0;
            for (uint i = 0; i < NT_STREAMS; ++i) {
                seq[i] = 0;
            }

            if (cur >= 0) {
                nt_cfg_at(now.slot, &cfg);
                pct   = cfg.local_pct;
                nouts = nt_bits(cfg.dut, false, outs);

                for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                    if (((cfg.inmask >> d) & 1u) == 0u) {
                        continue;
                    }

                    uint8_t feed[CUBE_DIMENSIONS], all[CUBE_DIMENSIONS];
                    const uint k = nt_feed_dims(cfg.dut, d, feed);
                    uint sh;

                    f_in[nfeeds]   = d;
                    f_link[nfeeds] = feed[0];
                    f_tpl_local[nfeeds] = wl_template(0u, feed, k, true,
                                                      &f_sh_local[nfeeds]);

                    for (uint o = 0; o < nouts; ++o) {
                        uint8_t eg[CUBE_DIMENSIONS];
                        const uint m = nt_egress_dims(cfg.dut, outs[o], eg);

                        for (uint h = 0; h < k; ++h) all[h] = feed[h];
                        for (uint h = 0; h < m; ++h) all[k + h] = eg[h];

                        f_tpl_fwd[nfeeds][o] =
                            wl_template(0u, all, k + m, false, &sh);
                    }

                    f_acc[nfeeds] = 0;
                    f_rr[nfeeds]  = 0;
                    nfeeds++;
                }
            }

            slot_window(t0, now.global, &win);
            continue;
        }

        if (cur < 0 || !slot_sending(&win, t)) {
            continue;
        }

        for (uint f = 0; f < nfeeds; ++f) {
            const uint link = f_link[f];

            if (!source_link_free(link)) {
                st.full++;
                continue;
            }

            /*
             * Local share spread evenly: at 50 % local and forward
             * alternate instead of coming in blocks.
             */
            uint32_t word;
            uint stream;

            f_acc[f] += pct;

            if (f_acc[f] >= 100u) {
                f_acc[f] -= 100u;
                stream = nt_stream(NT_KIND_LOCAL, f_in[f], 0u);
                word = f_tpl_local[f] |
                       (nt_payload(stream, seq[stream]) << f_sh_local[f]);
            } else {
                const uint o = f_rr[f];
                f_rr[f] = (o + 1u == nouts) ? 0u : o + 1u;
                stream = nt_stream(NT_KIND_FORWARD, f_in[f], outs[o]);
                word = f_tpl_fwd[f][o] |
                       (nt_payload(stream, seq[stream])
                        << (TOKEN_BITS * CUBE_DIMENSIONS));
            }

            source_send(link, word);

            seq[stream]++;
            st.sent[stream]++;
        }
    }
}
