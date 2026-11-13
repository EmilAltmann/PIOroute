#ifndef CPULOAD_H
#define CPULOAD_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "hardware/sync.h"

#include "slot.h"

/**
 * @file cpuload.h
 * @brief CPU load meter of core 0: main loop passes per window of the slot.
 *
 * ============================================================
 * Spare capacity instead of busy time
 * ============================================================
 *
 * The main loop of every workload mode polls: one pass checks the
 * clock, the receivers and the queues and does whatever is due. A pass
 * in which there is nothing to do always costs the same time p. Every
 * piece of work -- forwarding a packet, answering a request, an
 * interrupt -- makes its pass longer by exactly that work. In a window
 * of length T with work W the loop thus makes (T - W) / p passes, and
 *
 *     W / T = 1 - rate_under_load / rate_idle
 *
 * without having to know p, or to put a timer around every piece of
 * work. Measuring costs one compare and one increment per pass, the
 * same in every window.
 *
 * The loop counts in three windows of every slot (slot.h):
 *
 *   send    [send_a, send_b)                    1500 ms  under load
 *   quiet   [send_b + 100 ms, end - 60 ms)       240 ms  network empty
 *   noirq   [end - 50 ms, end - 10 ms)            40 ms  network empty,
 *                                                         interrupts off
 *
 * - network load of core 0 = 1 - (send / 1500) / (quiet / 240)
 * - interrupt share at idle = 1 - (quiet / 240) / (noirq / 40):
 *   what the USB stack and the timer cost core 0 when nothing happens
 *   (stdio_init_all() runs on core 0, so do its interrupts).
 *
 * The quiet window starts 100 ms after the end of sending: the
 * network has drained long before (processing time at most 100 us,
 * queues of a few packets). Both reference windows lie in the same
 * slot as the measurement, so drift, temperature or a slower USB port
 * cancel out. The noirq window ends 10 ms before the slot boundary,
 * so interrupts are on again at the rearm; core 1 prints its report
 * right after the boundary, long before the next noirq window.
 *
 * Only with CUBE_CPULOAD=ON (CPULOAD=1): the meter exists only then,
 * and the modes call it only then, so without it the loops are
 * unchanged.
 */

#ifndef CPULOAD
#define CPULOAD 0                     /**< 1: measure the CPU load (set by CMake) */
#endif

#define CPULOAD_SEND_MS    SLOT_SEND_MS  /**< Length of the send window in ms */
#define CPULOAD_QUIET_GAP_MS  100u    /**< From the end of sending to the quiet window in ms */
#define CPULOAD_QUIET_MS      240u    /**< Length of the quiet window in ms */
#define CPULOAD_NOIRQ_MS       40u    /**< Length of the window with interrupts off in ms */
#define CPULOAD_TAIL_MS        10u    /**< From the end of the noirq window to the slot boundary in ms */

#if CPULOAD

/**
 * @brief Passes of the main loop per window of one slot.
 */
typedef struct {
    uint32_t send;                    /**< passes in the send window */
    uint32_t quiet;                   /**< passes in the quiet window */
    uint32_t noirq;                   /**< passes in the window with interrupts off */
} cpuload_counts_t;

/**
 * @brief State of the meter in the running slot.
 */
typedef struct {
    cpuload_counts_t n;               /**< counts of this slot */
    uint32_t  spare;                  /**< counter for passes outside the windows */
    uint32_t *cur;                    /**< counter of the current phase */
    uint64_t  at[6];                  /**< phase boundaries, absolute us */
    uint64_t  next;                   /**< next boundary, UINT64_MAX = none */
    uint      phase;                  /**< index of the next boundary in at[] */
    uint32_t  irq;                    /**< saved interrupt state during noirq */
    bool      irq_off;                /**< interrupts are off (noirq window) */
} cpuload_t;

/**
 * @brief Put the meter at rest: count nothing until cpuload_start().
 *
 * @param c Meter.
 */
static inline void cpuload_init(cpuload_t *c)
{
    c->n       = (cpuload_counts_t) { 0, 0, 0 };
    c->cur     = &c->spare;
    c->next    = UINT64_MAX;
    c->phase   = 6u;
    c->irq_off = false;
}

/**
 * @brief Set up the meter for a slot.
 *
 * Phases: before send_a | send | gap | quiet | gap | noirq | tail.
 *
 * @param c Meter.
 * @param w Boundaries of the slot (slot_window()).
 */
static inline void cpuload_start(cpuload_t *c, const slot_win_t *w)
{
    c->n     = (cpuload_counts_t) { 0, 0, 0 };
    c->at[0] = w->send_a;
    c->at[1] = w->send_b;
    c->at[2] = w->send_b + (uint64_t) CPULOAD_QUIET_GAP_MS * 1000u;
    c->at[3] = c->at[2] + (uint64_t) CPULOAD_QUIET_MS * 1000u;
    c->at[5] = w->end - (uint64_t) CPULOAD_TAIL_MS * 1000u;
    c->at[4] = c->at[5] - (uint64_t) CPULOAD_NOIRQ_MS * 1000u;
    c->next  = c->at[0];
    c->phase = 0;
    c->cur   = &c->spare;
    c->irq_off = false;
}

/**
 * @brief Cross one or more phase boundaries (rare path of cpuload_tick()).
 *
 * @param c Meter.
 * @param t Current time in us.
 */
static void cpuload_step(cpuload_t *c, uint64_t t)
{
    while (c->phase < 6u && t >= c->at[c->phase]) {
        switch (c->phase++) {
        case 0: c->cur = &c->n.send;  break;
        case 2: c->cur = &c->n.quiet; break;
        case 4:
            c->irq     = save_and_disable_interrupts();
            c->irq_off = true;
            c->cur     = &c->n.noirq;
            break;
        case 5:
            restore_interrupts(c->irq);
            c->irq_off = false;
            c->cur     = &c->spare;
            break;
        default: c->cur = &c->spare; break;
        }
    }
    c->next = (c->phase < 6u) ? c->at[c->phase] : UINT64_MAX;
}

/**
 * @brief Count one pass of the main loop. Call once per pass.
 *
 * @param c Meter.
 * @param t Time of this pass in us (the loop reads it anyway).
 */
static inline void cpuload_tick(cpuload_t *c, uint64_t t)
{
    if (t >= c->next) {
        cpuload_step(c, t);
    }
    (*c->cur)++;
}

/**
 * @brief End of the slot: interrupts on again in any case.
 *
 * @param c Meter.
 * @return The counts of the slot.
 */
static inline cpuload_counts_t cpuload_stop(cpuload_t *c)
{
    if (c->irq_off) {
        restore_interrupts(c->irq);
        c->irq_off = false;
    }
    c->next = UINT64_MAX;
    c->cur  = &c->spare;
    return c->n;
}

/** printf format of the counts, appended to a slot report line. */
#define CPULOAD_FMT " loops_send=%lu loops_quiet=%lu loops_noirq=%lu"

/**
 * @brief printf arguments for ::CPULOAD_FMT.
 *
 * @param k The counts (cpuload_counts_t).
 */
#define CPULOAD_ARGS(k) \
    (unsigned long) (k).send, (unsigned long) (k).quiet, \
    (unsigned long) (k).noirq

#endif /* CPULOAD */

#endif /* CPULOAD_H */
