#ifndef REPORT_H
#define REPORT_H

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

#include "pico/stdlib.h"
/* Only with CUBE_LOG_USB=ON; the SDK then sets LIB_PICO_STDIO_USB. */
#if LIB_PICO_STDIO_USB
#include "pico/stdio_usb.h"
#endif
#include "hardware/sync.h"

/**
 * @file report.h
 * @brief Handing slot reports to core 1, and waiting for the console.
 *
 * ============================================================
 * Core 0 measures, core 1 writes
 * ============================================================
 *
 * Core 0 does NOT touch stdio -- neither printf nor getchar. Both
 * take locks in the SDK, and a core that runs into a lock in its loop
 * loses exactly what it is measuring. A debug print on core 0 once
 * let the RX FIFO fill up, the router got stuck at its PUSH, and flow
 * control pushed the brake through half the cube.
 *
 * So at the end of a slot core 0 stores its report as a struct and
 * increments a sequence number; core 1 sees the new number, copies
 * the report and prints it. No lock is needed: the next report only
 * comes two seconds later, core 1 is long done. The memory barrier
 * makes sure the report is completely written before the number
 * changes -- and that core 1 reads it only afterwards.
 */

/**
 * @brief Core 0: store a report and release it to core 1.
 *
 * @param slot  Shared report struct (not volatile).
 * @param seq   Counter (volatile uint32_t), gets incremented.
 * @param value The finished report of this slot.
 */
#define REPORT_PUBLISH(slot, seq, value) \
    do {                                 \
        (slot) = (value);                \
        __dmb();                         \
        (seq)++;                         \
    } while (0)

/**
 * @brief Core 1: is there a new report?
 *
 * Remembers the number so that every report is printed exactly once.
 * Afterwards the shared struct may be read.
 *
 * @param seq  Counter from REPORT_PUBLISH().
 * @param seen Last number seen (local to core 1).
 * @return true if a report arrived since the last call.
 */
#define REPORT_NEW(seq, seen) \
    ((seq) != (seen) ? (__dmb(), (seen) = (seq), true) : false)

/**
 * @brief Wait briefly for a USB console.
 *
 * So that the start messages are not lost -- but never for long:
 * after a cube reset the nodes have to be ready first, and a node
 * that waits seconds for a console that never comes misses the first
 * slots.
 *
 * Without USB output (CUBE_LOG_USB=OFF) there is nothing to wait
 * for; only the 600 ms of quiet remain, so that the start timing is
 * the same in both builds.
 *
 * @param max_ms Wait at most this long; then another 600 ms of quiet.
 */
static inline void console_wait(uint32_t max_ms)
{
#if LIB_PICO_STDIO_USB
    const absolute_time_t deadline = make_timeout_time_ms(max_ms);

    while (!stdio_usb_connected() &&
           absolute_time_diff_us(get_absolute_time(), deadline) > 0) {
        sleep_ms(50);
    }
#else
    (void) max_ms;
#endif

    sleep_ms(600);
}

#ifndef CUBE_COMMIT
#define CUBE_COMMIT "unknown"         /**< Commit the build came from (set by CMake) */
#endif
#ifndef CUBE_BUILD_INFO
#define CUBE_BUILD_INFO ""            /**< Test mode options of the build (set by CMake) */
#endif

/** The version line comes with the first and then every this many reports. */
#define VERSION_EVERY_REPORTS 32u

/**
 * @brief Core 1: print the version line, regularly between the reports.
 *
 * Called before every slot report. It is written with the first report
 * after start or reset and then with every ::VERSION_EVERY_REPORTS-th.
 * The first line thus lands behind the reset in the log -- tools/bench
 * would discard a start message together with the lead time --, and
 * the repetition replaces a line that got lost while a USB port
 * reconnected. The source, which does not restart on a cube reset,
 * sets *count back to 0 after every reset.
 *
 * Format: "VERSION node=0110 commit=1ea0af9 mode=workload ..."
 *
 * @param count Report counter of the caller.
 * @param node  Address of this board as text.
 */
static inline void version_report(uint32_t *count, const char *node)
{
    if (*count % VERSION_EVERY_REPORTS == 0u) {
        printf("VERSION node=%s commit=%s %s\n",
               node, CUBE_COMMIT, CUBE_BUILD_INFO);
    }
    (*count)++;
}

#endif /* REPORT_H */
