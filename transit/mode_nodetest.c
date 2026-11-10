#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "workload.h"
#include "nodetest.h"
#include "report.h"
#include "node_hw.h"

/**
 * @file transit/mode_nodetest.c
 * @brief Node test, transit node: count and inject as the DUT.
 *
 * ============================================================
 * Node test -- transit node
 * ============================================================
 *
 * If this node is the DUT of the slot, it counts the locally delivered
 * packets per input, checks their sequence and, if requested, injects
 * packets itself, round-robin over all outputs.
 *
 * If it is not, its PIO forwards at most a single feed or egress
 * stream. NOTHING may then arrive locally; whatever does arrive is
 * reported as NTSTRAY. That also exposes a DUT that sends traffic in
 * the wrong direction.
 */

/**
 * @brief Slot report of the transit node, from core 0 to core 1.
 */
typedef struct {
    uint16_t slot;                     /**< slot in the pass */
    uint16_t pass;                     /**< pass since the reset */
    bool     dut;                      /**< is this node the DUT of the slot? */
    uint32_t rx[CUBE_DIMENSIONS];      /**< received locally per input */
    uint32_t gaps[CUBE_DIMENSIONS];    /**< sequence gaps per input */
    int32_t  first[CUBE_DIMENSIONS];   /**< first number seen per input, -1 = none */
    uint32_t inj[CUBE_DIMENSIONS];     /**< injected per output */
    uint32_t inj_full;                 /**< how often the injector FIFO was full */
    uint32_t stray;                    /**< packets delivered here by mistake */
    int32_t  first_err;                /**< us from slot start to the first error, -1 = none */
    uint32_t word;                     /**< raw word of the first stray packet */
    uint32_t pc_err;                   /**< program counters at the first error (node_pcs()) */
    uint32_t pc_end;                   /**< program counters at the end of the slot (node_pcs()) */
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
    char here[8];

    addr_str(NODE_ADDRESS, here);

    while (true) {
        if (REPORT_NEW(report_seq, seen)) {
            version_report(&reports, here);

            const report_t r = report;
            nt_cfg_t c;
            char msk[8];

            nt_cfg_at(r.slot, &c);
            addr_str(c.inmask, msk);

            if (r.dut) {
                printf("NTDUT slot=%u pass=%u node=%s inputs=%s "
                       "local=%u inject=%u received=",
                       (unsigned) r.slot, (unsigned) r.pass,
                       here, msk, (unsigned) c.local_pct,
                       (unsigned) c.inject);

                for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                    printf("%s%u:%lu:%lu:%ld", d ? "," : "", d,
                           (unsigned long) r.rx[d],
                           (unsigned long) r.gaps[d],
                           (long) r.first[d]);
                }

                printf(" injected=");
                for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                    printf("%s%u:%lu", d ? "," : "", d,
                           (unsigned long) r.inj[d]);
                }

                printf(" inject_full=%lu stray=%lu first_error_us=%ld "
                       "word=%08lx pc_error=%08lx pc_end=%08lx\n",
                       (unsigned long) r.inj_full,
                       (unsigned long) r.stray,
                       (long) r.first_err,
                       (unsigned long) r.word,
                       (unsigned long) r.pc_err,
                       (unsigned long) r.pc_end);
            } else if (r.stray) {
                char dut[8];

                addr_str(c.dut, dut);
                printf("NTSTRAY slot=%u pass=%u node=%s dut=%s n=%lu "
                       "first_error_us=%ld word=%08lx\n",
                       (unsigned) r.slot, (unsigned) r.pass,
                       here, dut, (unsigned long) r.stray,
                       (long) r.first_err,
                       (unsigned long) r.word);
            }
        }

        tight_loop_contents();
    }
}

void mode_run(void)
{
    const uint total = nt_slots();

    nt_cfg_t   cfg = { 0, 0, 0, 0 };
    slot_pos_t now = { -1, 0, 0 };
    slot_win_t win = { 0, 0, 0, 0 };
    int32_t    cur = -2;
    bool       is_dut = false;

    /* Counters of the running slot; at the end of the slot they become the report. */
    report_t  st = { 0 };
    uint32_t  last[CUBE_DIMENSIONS];
    uint32_t  inj_seq[CUBE_DIMENSIONS];
    uint32_t  inj_tpl[CUBE_DIMENSIONS];
    uint      inj_sh[CUBE_DIMENSIONS];
    uint8_t   outs[CUBE_DIMENSIONS];
    uint      nouts = 0, inj_rr = 0;

    printf("Node test: %u slots, injector SM %u.\n", total, input_count);

    multicore_launch_core1(core1_main);

    while (true) {
        const uint64_t t   = time_us_64();
        const uint32_t t32 = (uint32_t) t;

        if (t >= win.end) {
            if (cur >= 0) {
                st.slot   = now.slot;
                st.pass   = now.pass;
                st.dut    = is_dut;
                st.pc_end = node_pcs();
                REPORT_PUBLISH(report, report_seq, st);
            }

            slot_pos(t, total, &now);
            if (slot_rearm_due(cur)) {
                node_rearm();
            }

            cur = now.global;
            st  = (report_t) { .first_err = -1 };
            for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                st.first[d] = -1;
                last[d] = 0;
                inj_seq[d] = 0;
            }
            inj_rr = 0;

            is_dut = false;

            if (cur >= 0) {
                nt_cfg_at(now.slot, &cfg);
                is_dut = (cfg.dut == (uint8_t) NODE_ADDRESS);

                if (is_dut) {
                    nouts = nt_bits(NODE_ADDRESS, false, outs);

                    for (uint o = 0; o < nouts; ++o) {
                        uint8_t eg[CUBE_DIMENSIONS];
                        const uint m = nt_egress_dims(NODE_ADDRESS,
                                                      outs[o], eg);
                        inj_tpl[o] = wl_template(NODE_ADDRESS, eg, m,
                                                 false, &inj_sh[o]);
                    }
                }
            }

            slot_window(0, now.global, &win);
            continue;
        }

        uint32_t word;

        while (node_receive(&word)) {
            const uint32_t payload = word & ((1u << PAYLOAD_BITS) - 1u);
            const uint stream = payload >> 18;
            const uint kind = stream >> 4;
            const uint in = (stream >> 2) & 3u;

            if (!is_dut || kind != NT_KIND_LOCAL ||
                ((cfg.inmask >> in) & 1u) == 0u) {
                st.stray++;
                if (st.first_err < 0) {
                    st.first_err = (int32_t) (t32 - win.begin32);
                    st.word      = word;
                    st.pc_err    = node_pcs();
                }
                continue;
            }

            const uint32_t seq = payload & NT_SEQ_MASK;

            if (st.first[in] < 0) {
                st.first[in] = (int32_t) seq;
            } else if (seq != ((last[in] + 1u) & NT_SEQ_MASK)) {
                st.gaps[in]++;
                if (st.first_err < 0) {
                    st.first_err = (int32_t) (t32 - win.begin32);
                    st.word      = word;
                    st.pc_err    = node_pcs();
                }
            }

            last[in] = seq;
            st.rx[in]++;
        }

        /*
         * Inject only inside the send window, so that nothing is in
         * flight any more when everybody rearms at the end of the slot.
         */
        if (is_dut && cfg.inject && slot_sending(&win, t)) {
            if (node_inject_full()) {
                st.inj_full++;
            } else {
                const uint o = inj_rr;
                const uint d = outs[o];
                const uint stream = nt_stream(NT_KIND_INJECT, 0u, d);

                inj_rr = (o + 1u == nouts) ? 0u : o + 1u;

                node_inject(inj_tpl[o] |
                            (nt_payload(stream, inj_seq[d])
                             << inj_sh[o]));
                inj_seq[d]++;
                st.inj[d]++;
            }
        }
    }
}
