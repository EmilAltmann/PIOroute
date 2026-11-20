#ifndef CYCLES_H
#define CYCLES_H

#include <stdint.h>
#include <stdbool.h>

#include <stdio.h>

#include "pico/stdlib.h"

/**
 * @file cycles.h
 * @brief Cycle accounting of core 0: every interrupt counted and timed,
 *        the transport calls of the mode timed, all in CPU clock cycles.
 *
 * ============================================================
 * Clock cycles instead of loop passes
 * ============================================================
 *
 * The CPU load meter (cpuload.h) measures how much shorter an idle main
 * loop gets; it cannot say where the time goes, and it hides the
 * constant cost of a pass. This accounting counts directly, in cycles
 * of the system clock:
 *
 * - **every interrupt of core 0**: count and cycles per IRQ number.
 *   cycles_init() bends every vector in the RAM vector table that has
 *   a handler to cycles_shim(); the shim reads SysTick, calls the
 *   original handler and reads SysTick again. Nested interrupts are
 *   taken out of the handler they preempted.
 * - **the time interrupts take from the main loop** ("steal"): per
 *   interrupt its handler time plus the entry, exit and shim around it.
 * - **the transport calls of the mode** (net_receive() with and without
 *   a word, net_inject()): the mode reads SysTick around them via
 *   cycles_start() / cycles_op_end(); interrupts that hit inside are
 *   taken out again, so nothing is counted twice.
 *
 * SysTick runs from the processor clock (CLKSOURCE = 1) as a 24-bit
 * down counter, wraps every 134 ms at 125 MHz -- far longer than
 * anything timed here. The pico-sdk does not use it on the RP2040.
 *
 * What the accounting itself costs is calibrated once at the start
 * (cycles_calibrate(), on a spare user IRQ) and printed with every
 * report, so that the analysis can subtract it:
 *
 *   rd    an empty timed call, cycles_start() + cycles_op_end()
 *         (offset of every timed call)
 *   rt    an empty interrupt, as the thread (in flash, like the mode
 *         loop) sees it: entry + return + exit. Measured as the
 *         difference of the same instructions with and without
 *         triggering it, so it does not matter when exactly it is taken.
 *   rtr   the same with the thread running from RAM
 *   rts   the same through the shim
 *   ge    what the shim measures for that empty handler (call + reads)
 *   base, baser  the trigger instructions without interrupt
 *
 * True cost of n interrupts with measured handler cycles c:
 *   n * rt + c - n * ge.
 *
 * Only with CUBE_CYCLES=ON (CYCLES=1); without it nothing here exists.
 *
 * With CUBE_CYCLES_PASS=ON (CYCLES_PASS=1) the mode times whole passes
 * of its main loop instead of the transport calls, by kind of pass
 * (transit/mode_workload.c). Every cycle of core 0 is then in a pass,
 * in an interrupt or in the few instructions between two passes.
 */

#ifndef CYCLES
#define CYCLES 0                      /**< 1: cycle accounting (set by CMake) */
#endif

#ifndef CYCLES_PASS
#define CYCLES_PASS 0                 /**< 1: time whole passes, not the calls (set by CMake) */
#endif

#if CYCLES

#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/clocks.h"
#include "hardware/structs/systick.h"
#include "hardware/structs/scb.h"
#include "hardware/structs/nvic.h"

#define CYCLES_MASK 0x00FFFFFFu       /**< SysTick is a 24-bit counter */
#define CYCLES_IRQS 32u               /**< IRQ lines of the RP2040 */

/**
 * @brief Count and cycles of one kind of event.
 */
typedef struct {
    uint32_t n;                       /**< number of events */
    uint32_t cyc;                     /**< cycles, summed */
} cycles_op_t;

/**
 * @brief Interrupts of core 0 since the last cycles_take().
 */
typedef struct {
    cycles_op_t irq[CYCLES_IRQS];     /**< per IRQ: count, handler cycles without nested ones */
    uint32_t steal;                   /**< cycles the interrupts took from the main loop */
    uint32_t nested;                  /**< interrupts that preempted another one */
    uint32_t other_core;              /**< interrupts through the shim on core 1 (not timed) */
} cycles_irq_t;

/**
 * @brief Calibration of the accounting, see the file comment.
 */
typedef struct {
    uint32_t rd;                      /**< an empty timed call (offset of every one) */
    uint32_t rt;                      /**< empty interrupt, thread in flash, no shim */
    uint32_t rtr;                     /**< the same with the thread in RAM */
    uint32_t rts;                     /**< empty interrupt through the shim (thread in flash) */
    uint32_t ge;                      /**< handler cycles the shim measures for it */
    uint32_t base;                    /**< the trigger sequence without interrupt, flash */
    uint32_t baser;                   /**< the same in RAM */
    uint32_t clk;                     /**< system clock in Hz */
} cycles_cal_t;

static cycles_irq_t    cycles_acc;              /**< written by the shim */
static irq_handler_t   cycles_orig[CYCLES_IRQS];/**< the original handlers */
static volatile uint32_t cycles_child;          /**< gross cycles of interrupts inside the current level */
static uint32_t        cycles_depth;            /**< nesting depth of the shim */
static uint32_t        cycles_ovh;              /**< cost of an interrupt outside its gross window (rts - ge) */
static uint32_t        cycles_other;            /**< interrupts on core 1 */
static uint32_t        cycles_steal_seen;       /**< cycles_child at the last cycles_take() */
static cycles_cal_t    cycles_cal;              /**< calibration, see cycles_calibrate() */

/**
 * @brief Start of a timed call: SysTick and the interrupt total, together.
 */
typedef struct {
    uint32_t t;                       /**< SysTick value (counts down) */
    uint32_t s;                       /**< cycles_child at that moment */
} cycles_mark_t;

/**
 * @brief Begin a timed call.
 *
 * Both values are read with interrupts masked, so that an interrupt
 * falls either completely inside the timed stretch or outside it.
 *
 * @return The mark for cycles_op_end().
 */
static inline cycles_mark_t cycles_start(void)
{
    const uint32_t irq_state = save_and_disable_interrupts();
    const cycles_mark_t m = { systick_hw->cvr, cycles_child };

    restore_interrupts(irq_state);
    return m;
}

/**
 * @brief Close a timed call: add its cycles without interrupts.
 *
 * Includes the offset of the measurement itself (calibration rd).
 *
 * @param op Account to add to.
 * @param m  cycles_start() before the call.
 */
static inline void cycles_op_end(cycles_op_t *op, cycles_mark_t m)
{
    const uint32_t irq_state = save_and_disable_interrupts();
    const uint32_t t = systick_hw->cvr;
    const uint32_t s = cycles_child;

    restore_interrupts(irq_state);
    op->n++;
    op->cyc += ((m.t - t) & CYCLES_MASK) - (s - m.s);
}

/**
 * @brief Handler bent into every used vector: time the original one.
 *
 * In RAM, like the transport handlers. Interrupts are masked only for
 * the bookkeeping at both ends; the original handler runs with them on,
 * so the priorities stay as they were.
 */
static void __not_in_flash_func(cycles_shim)(void)
{
    const uint irq = __get_current_exception() - VTABLE_FIRST_IRQ;

    if (get_core_num() != 0u) {
        cycles_other++;
        cycles_orig[irq]();
        return;
    }

    __asm volatile ("cpsid i" ::: "memory");
    const uint32_t saved = cycles_child;
    if (cycles_depth++) {
        cycles_acc.nested++;
    }
    cycles_child = 0;
    const uint32_t t0 = systick_hw->cvr;
    __asm volatile ("cpsie i" ::: "memory");

    cycles_orig[irq]();

    __asm volatile ("cpsid i" ::: "memory");
    const uint32_t gross = (t0 - systick_hw->cvr) & CYCLES_MASK;
    cycles_acc.irq[irq].n++;
    cycles_acc.irq[irq].cyc += gross - cycles_child;
    cycles_child = saved + gross + cycles_ovh;
    cycles_depth--;
    __asm volatile ("cpsie i" ::: "memory");
}

/**
 * @brief Empty handler for the calibration.
 */
static void __not_in_flash_func(cycles_cal_empty)(void)
{
}

/**
 * @brief Vector table of core 0 (in RAM).
 *
 * @return Pointer to the first entry.
 */
static inline irq_handler_t *cycles_vtable(void)
{
    return (irq_handler_t *) scb_hw->vtor;
}

/**
 * @brief One trigger of @p bit in NVIC_ISPR, timed from the thread.
 *
 * DSB/ISB and the NOPs make sure the interrupt is taken before the
 * second read. With @p bit = 0 nothing fires: the same instructions
 * without the interrupt, the base to subtract.
 *
 * @param bit IRQ bit, or 0.
 * @return Cycles between the two reads.
 */
static __force_inline uint32_t cycles_fire(uint32_t bit)
{
    const uint32_t t0 = systick_hw->cvr;

    nvic_hw->ispr = bit;
    __asm volatile ("dsb\n isb\n nop\n nop\n nop\n nop" ::: "memory");
    return (t0 - systick_hw->cvr) & CYCLES_MASK;
}

/**
 * @brief cycles_fire() with the thread running from RAM.
 *
 * @param bit IRQ bit, or 0.
 * @return Cycles between the two reads.
 */
static uint32_t __not_in_flash_func(cycles_fire_ram)(uint32_t bit)
{
    return cycles_fire(bit);
}

/**
 * @brief Minimum of 32 calls of a trigger function.
 *
 * The minimum, so that a USB or timer interrupt in between does not
 * count.
 *
 * @param fire cycles_fire or cycles_fire_ram.
 * @param bit  IRQ bit, or 0.
 * @return The smallest time.
 */
static uint32_t cycles_min_fire(uint32_t (*fire)(uint32_t), uint32_t bit)
{
    uint32_t best = UINT32_MAX;

    for (uint k = 0; k < 32; ++k) {
        const uint32_t d = fire(bit);
        if (d < best) {
            best = d;
        }
    }
    return best;
}

/**
 * @brief Measure what the accounting costs (see the file comment).
 *
 * On a spare user IRQ with an empty handler: once directly, once
 * through the shim; each against the same instructions without an
 * interrupt.
 */
static void cycles_calibrate(void)
{
    cycles_cal_t c = { UINT32_MAX, 0, 0, 0, 0, 0, 0, clock_get_hz(clk_sys) };

    for (uint k = 0; k < 16; ++k) {
        cycles_op_t empty = { 0, 0 };

        cycles_op_end(&empty, cycles_start());
        if (empty.cyc < c.rd) {
            c.rd = empty.cyc;
        }
    }

    const int irq = user_irq_claim_unused(false);

    if (irq >= 0) {
        irq_handler_t *vt = cycles_vtable();
        const uint32_t bit = 1u << irq;

        irq_set_exclusive_handler((uint) irq, cycles_cal_empty);
        irq_set_enabled((uint) irq, true);

        c.base  = cycles_min_fire(cycles_fire, 0);
        c.rt    = cycles_min_fire(cycles_fire, bit) - c.base;
        c.baser = cycles_min_fire(cycles_fire_ram, 0);
        c.rtr   = cycles_min_fire(cycles_fire_ram, bit) - c.baser;

        cycles_orig[irq] = cycles_cal_empty;
        vt[VTABLE_FIRST_IRQ + (uint) irq] = cycles_shim;

        uint32_t best = UINT32_MAX;
        for (uint k = 0; k < 32; ++k) {
            const uint32_t before = cycles_acc.irq[irq].cyc;
            const uint32_t d = cycles_fire(bit);
            const uint32_t g = cycles_acc.irq[irq].cyc - before;
            if (d < best) {
                best = d;
                c.ge = g;
            }
        }
        c.rts = best - c.base;

        irq_set_enabled((uint) irq, false);
        vt[VTABLE_FIRST_IRQ + (uint) irq] = cycles_cal_empty;
        irq_remove_handler((uint) irq, cycles_cal_empty);
        user_irq_unclaim((uint) irq);
    }

    cycles_cal = c;
    cycles_ovh = (irq >= 0) ? c.rts - c.ge : 0u;
}

/**
 * @brief Bend every used vector of core 0 to the shim.
 *
 * Safe to call again: vectors already bent stay as they are, handlers
 * installed since then get bent too.
 *
 * @return Bit mask of the IRQs that go through the shim.
 */
static uint32_t cycles_wrap(void)
{
    irq_handler_t *vt = cycles_vtable();
    uint32_t mask = 0;
    const uint32_t irq_state = save_and_disable_interrupts();

    for (uint i = 0; i < CYCLES_IRQS; ++i) {
        irq_handler_t h = vt[VTABLE_FIRST_IRQ + i];

        if (h == cycles_shim) {
            mask |= 1u << i;
        } else if (irq_has_handler(i)) {
            cycles_orig[i] = h;
            vt[VTABLE_FIRST_IRQ + i] = cycles_shim;
            mask |= 1u << i;
        }
    }
    restore_interrupts(irq_state);
    return mask;
}

/**
 * @brief Start SysTick, calibrate, bend the vectors, counters at zero.
 *
 * Call on core 0 after every handler is installed (after net_init()).
 *
 * @return Bit mask of the IRQs that go through the shim.
 */
static uint32_t cycles_init(void)
{
    systick_hw->csr = 0;
    systick_hw->rvr = CYCLES_MASK;
    systick_hw->cvr = 0;
    systick_hw->csr = 0x5u;           /* ENABLE | CLKSOURCE = processor clock */

    cycles_calibrate();

    const uint32_t mask = cycles_wrap();
    const uint32_t irq_state = save_and_disable_interrupts();

    cycles_acc = (cycles_irq_t) { 0 };
    cycles_steal_seen = cycles_child;
    restore_interrupts(irq_state);
    return mask;
}

/**
 * @brief Hand out the interrupt counts since the last call, start anew.
 *
 * @param out Destination.
 */
static inline void cycles_take(cycles_irq_t *out)
{
    const uint32_t irq_state = save_and_disable_interrupts();

    *out = cycles_acc;
    out->steal = cycles_child - cycles_steal_seen;
    out->other_core = cycles_other;
    cycles_steal_seen = cycles_child;
    cycles_acc = (cycles_irq_t) { 0 };
    cycles_other = 0;
    restore_interrupts(irq_state);
}

/** printf format of the calibration, appended to a slot report line. */
#define CYCLES_CAL_FMT " cyc_clk=%lu cyc_cal=%lu,%lu,%lu,%lu,%lu,%lu,%lu"

/**
 * @brief printf arguments for ::CYCLES_CAL_FMT.
 *
 * @param c The calibration (cycles_cal_t).
 */
#define CYCLES_CAL_ARGS(c) \
    (unsigned long) (c).clk, (unsigned long) (c).rd, (unsigned long) (c).rt, \
    (unsigned long) (c).rtr, (unsigned long) (c).rts, (unsigned long) (c).ge, \
    (unsigned long) (c).base, (unsigned long) (c).baser

/**
 * @brief Print the interrupt counts as " cyc_irq=N:n:c;N:n:c ..." fields.
 *
 * Only IRQs that fired; then steal, nested and other_core.
 *
 * @param r The counts of one slot.
 */
static inline void cycles_print_irq(const cycles_irq_t *r)
{
    printf(" cyc_irq=");
    bool first = true;
    for (uint i = 0; i < CYCLES_IRQS; ++i) {
        if (r->irq[i].n) {
            printf("%s%u:%lu:%lu", first ? "" : ";", i,
                   (unsigned long) r->irq[i].n, (unsigned long) r->irq[i].cyc);
            first = false;
        }
    }
    if (first) {
        printf("-");
    }
    printf(" cyc_steal=%lu cyc_nested=%lu cyc_core1=%lu",
           (unsigned long) r->steal, (unsigned long) r->nested,
           (unsigned long) r->other_core);
}

#endif /* CYCLES */

#endif /* CYCLES_H */
