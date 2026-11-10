#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "packet.h"
#include "slot.h"
#include "bench.h"
#include "report.h"
#include "sink_hw.h"

/**
 * @file sink/mode_bench.c
 * @brief Single-path benchmark, sink: target of 64 of the 152 paths.
 *
 * ============================================================
 * Single-path benchmark -- sink side
 * ============================================================
 *
 * The sink is the target of 64 of the 152 paths: 24 of them come from
 * the source, the other 40 from an injecting transit node.
 *
 * It has to know HOW MANY tokens still precede the packet. That
 * depends on the start node -- a packet injected at 1101 has passed
 * only one node, a source packet four. Both follow from the path of
 * the slot, so no separate switch is needed for it.
 */

/**
 * @brief Slot report of the sink, from core 0 to core 1.
 */
typedef struct {
    uint16_t slot;                /**< slot in the pass */
    uint16_t pass;                /**< pass since the reset */
    uint32_t rx;                  /**< packets received */
    uint32_t maxseq;              /**< largest number seen */
    uint32_t gaps;                /**< sequence gaps */
    int32_t  first;               /**< first number seen, -1 = none */
    uint32_t stray;               /**< packets delivered here by mistake */
    uint32_t stray_mask;          /**< markers of the stray packets */
    uint32_t stray_dim;           /**< inputs on which they arrived */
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
            bench_path_t p;
            char path_s[32], from_s[8], to_s[8];

            bench_path_at(r.slot, &p);
            bench_path_str(&p, path_s);
            addr_str(p.start, from_s);
            addr_str(p.target, to_s);

            if (p.target == SINK_ADDRESS) {
                printf("BENCH slot=%u pass=%u from=%s to=%s "
                       "path=%s hops=%u received=%lu sent=%lu "
                       "gaps=%lu first=%ld\n",
                       (unsigned) r.slot, (unsigned) r.pass,
                       from_s, to_s, path_s, (unsigned) p.hops,
                       (unsigned long) r.rx,
                       (unsigned long) (r.rx ? r.maxseq + 1u : 0u),
                       (unsigned long) r.gaps,
                       (long) r.first);
            }

            if (r.stray) {
                printf("BENCHSTRAY slot=%u node=1111 path=%s n=%lu "
                       "markers=%04lx inputs=%lx\n",
                       (unsigned) r.slot, path_s,
                       (unsigned long) r.stray,
                       (unsigned long) r.stray_mask,
                       (unsigned long) r.stray_dim);
            }
        }

        tight_loop_contents();
    }
}

void mode_run(void)
{
    bench_path_t path = { 0 };
    slot_pos_t   now  = { -1, 0, 0 };
    slot_win_t   win  = { 0, 0, 0, 0 };

    bool    is_rx = false;
    uint    shift = 0;
    uint    want_dim = 0;
    int32_t cur = -2;

    uint32_t rx = 0, maxseq = 0, gaps = 0, lastseq = 0;
    uint32_t stray = 0, stray_mask = 0, stray_dim = 0;
    int32_t  firstseq = -1;
    bool     first = true;

    printf("Single-path benchmark: %u paths (self-check %u), "
           "slot %u ms. Target of 64 paths.\n",
           (unsigned) BENCH_PATHS, bench_count(), (unsigned) SLOT_MS);

    multicore_launch_core1(core1_main);

    while (true) {
        const uint64_t t = time_us_64();
        const bool boundary = (t >= win.end);

        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            uint32_t value;

            while (sink_receive(d, &value)) {
                const uint32_t payload =
                    (value >> shift) & ((1u << PAYLOAD_BITS) - 1u);

                const uint marker = (payload >> 20) & 0xfu;

                if (!is_rx || d != want_dim || marker != path.start) {
                    stray++;
                    stray_mask |= 1u << marker;
                    stray_dim  |= 1u << d;
                    continue;
                }

                const uint32_t seq = payload & 0x0fffffu;

                if (first) {
                    firstseq = (int32_t) seq;
                } else if (seq != ((lastseq + 1u) & 0x0fffffu)) {
                    gaps++;
                }

                first   = false;
                lastseq = seq;

                if (seq > maxseq) {
                    maxseq = seq;
                }

                rx++;
            }
        }

        if (!boundary) {
            continue;
        }

        if (cur >= 0 && (is_rx || stray)) {
            const report_t r = {
                .slot       = now.slot,
                .pass       = now.pass,
                .rx         = rx,
                .maxseq     = maxseq,
                .gaps       = gaps,
                .first      = firstseq,
                .stray      = stray,
                .stray_mask = stray_mask,
                .stray_dim  = stray_dim,
            };
            REPORT_PUBLISH(report, report_seq, r);
        }

        slot_pos(t, BENCH_PATHS, &now);

        if (slot_rearm_due(cur)) {
            sink_rearm();
        }

        cur = now.global;

        rx = 0; maxseq = 0; gaps = 0; lastseq = 0;
        stray = 0; stray_mask = 0; stray_dim = 0;
        firstseq = -1; first = true;

        const bool valid = (now.global >= 0) &&
                           bench_path_at(now.slot, &path);

        is_rx = valid && (path.target == SINK_ADDRESS);

        /* On which input the packet MUST arrive. */
        want_dim = is_rx ? path.dim[path.hops - 1u] : 0u;
        shift    = is_rx ? bench_payload_shift(&path) : 0u;

        slot_window(0, now.global, &win);
    }
}
