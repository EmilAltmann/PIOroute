#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "nodetest.h"
#include "report.h"
#include "sink_hw.h"

/**
 * @file sink/mode_nodetest.c
 * @brief Node test, sink: bookkeeping per stream and arrival input.
 *
 * ============================================================
 * Node test -- sink
 * ============================================================
 *
 * Keeps books per stream: forwarded (input x output of the DUT) and
 * injected (per output). A stream may only arrive on the sink input
 * where its egress route ends -- everything else is misrouting and is
 * counted as stray.
 */

/**
 * @brief Slot report of the sink, from core 0 to core 1.
 */
typedef struct {
    uint16_t slot;                /**< slot in the pass */
    uint16_t pass;                /**< pass since the reset */
    uint32_t count[NT_STREAMS];   /**< packets received per stream */
    uint32_t gaps[NT_STREAMS];    /**< sequence gaps per stream */
    int32_t  first[NT_STREAMS];   /**< first number seen per stream, -1 = none */
    uint64_t expect;              /**< bit mask of the expected streams */
    uint32_t stray;               /**< packets delivered here by mistake */
    int32_t  first_err;           /**< us from slot start to the first error, -1 = none */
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
            nt_cfg_t c;
            char dut[8], msk[8];

            nt_cfg_at(r.slot, &c);
            addr_str(c.dut, dut);
            addr_str(c.inmask, msk);

            printf("NTRX slot=%u pass=%u dut=%s inputs=%s "
                   "local=%u inject=%u stray=%lu first_error_us=%ld s=",
                   (unsigned) r.slot, (unsigned) r.pass,
                   dut, msk, (unsigned) c.local_pct, (unsigned) c.inject,
                   (unsigned long) r.stray, (long) r.first_err);

            bool first = true;

            for (uint i = 0; i < NT_STREAMS; ++i) {
                if (((r.expect >> i) & 1u) || r.count[i]) {
                    printf("%s%u:%lu:%lu:%ld", first ? "" : ",", i,
                           (unsigned long) r.count[i],
                           (unsigned long) r.gaps[i],
                           (long) r.first[i]);
                    first = false;
                }
            }
            printf("\n");
        }

        tight_loop_contents();
    }
}

void mode_run(void)
{
    const uint total = nt_slots();

    /* Counters of the running slot; at the end of the slot they become the report. */
    report_t   st;
    uint32_t   last[NT_STREAMS];
    uint8_t    arrive[NT_STREAMS];      /* expected sink input */

    nt_cfg_t   cfg;
    slot_pos_t now = { -1, 0, 0 };
    slot_win_t win = { 0, 0, 0, 0 };
    int32_t    cur = -2;

    st = (report_t) { .first_err = -1 };
    for (uint i = 0; i < NT_STREAMS; ++i) {
        st.first[i] = -1;
        last[i] = 0;
        arrive[i] = 0;
    }

    printf("Node test: %u slots, sink.\n", total);

    multicore_launch_core1(core1_main);

    while (true) {
        const uint64_t t = time_us_64();
        const bool boundary = (t >= win.end);

        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            uint32_t value;

            while (sink_receive(d, &value)) {
                const uint32_t payload =
                    value & ((1u << PAYLOAD_BITS) - 1u);
                const uint i = payload >> 18;

                if (cur < 0 || ((st.expect >> i) & 1u) == 0u ||
                    arrive[i] != d) {
                    st.stray++;
                    if (st.first_err < 0) {
                        st.first_err = (int32_t) ((uint32_t) t - win.begin32);
                    }
                    continue;
                }

                const uint32_t seq = payload & NT_SEQ_MASK;

                if (st.first[i] < 0) {
                    st.first[i] = (int32_t) seq;
                } else if (seq != ((last[i] + 1u) & NT_SEQ_MASK)) {
                    st.gaps[i]++;
                    if (st.first_err < 0) {
                        st.first_err = (int32_t) ((uint32_t) t - win.begin32);
                    }
                }

                last[i] = seq;
                st.count[i]++;
            }
        }

        if (!boundary) {
            continue;
        }

        if (cur >= 0) {
            st.slot = now.slot;
            st.pass = now.pass;
            REPORT_PUBLISH(report, report_seq, st);
        }

        slot_pos(t, total, &now);
        if (slot_rearm_due(cur)) {
            sink_rearm();
        }

        cur = now.global;
        st  = (report_t) { .first_err = -1 };
        for (uint i = 0; i < NT_STREAMS; ++i) {
            st.first[i] = -1;
            last[i] = 0;
        }

        if (cur >= 0) {
            uint8_t outs[CUBE_DIMENSIONS];

            nt_cfg_at(now.slot, &cfg);
            const uint m = nt_bits(cfg.dut, false, outs);

            for (uint o = 0; o < m; ++o) {
                const uint sd = nt_sink_dim(cfg.dut, outs[o]);

                /* Forwarded only if not everything stays local. */
                if (cfg.local_pct < 100u) {
                    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                        if ((cfg.inmask >> d) & 1u) {
                            const uint i = nt_stream(NT_KIND_FORWARD, d, outs[o]);
                            st.expect |= 1ull << i;
                            arrive[i] = (uint8_t) sd;
                        }
                    }
                }

                if (cfg.inject) {
                    const uint i = nt_stream(NT_KIND_INJECT, 0u, outs[o]);
                    st.expect |= 1ull << i;
                    arrive[i] = (uint8_t) sd;
                }
            }
        }

        slot_window(0, now.global, &win);
    }
}
