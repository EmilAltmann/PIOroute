#ifndef FAULT_H
#define FAULT_H

#include <stdbool.h>
#include <stdint.h>

#include "pico/stdlib.h"
#include "hardware/structs/iobank0.h"
#include "hardware/sync.h"

#include "slot.h"
#include "node_hw.h"

/**
 * @file fault.h
 * @brief Fault injection: an extra pulse on the output strobe of a transit node.
 *
 * ============================================================
 * Deliberate framing faults (CMake option CUBE_FAULT)
 * ============================================================
 *
 * A receiver counts the strobe edges of a packet; one edge too many
 * and it is one bit ahead of the sender from then on. That is the bit
 * slip the long runs found on the router edges -- rare, ~1e-9 per
 * packet, much too rare to study how the network deals with it.
 *
 * Here one transit node (FAULT_NODE) produces such an edge itself, at
 * a known moment: in every FAULT_EVERY-th slot, in the middle of the
 * send window, it inverts its output strobe on the pad for a few
 * cycles. The pad override (IO_BANK0 OUTOVER) acts behind the PIO; the
 * router state machine does not notice anything. The receiver sees a
 * pulse as wide as a real strobe (4 cycles) and shifts in one bit that
 * was never sent.
 *
 * All outputs of a transit node share the one strobe pin
 * (PIN_OUT_STROBE). The pulse thus hits the receiver whose SELECT is
 * set at that moment; if none is set, no packet is under way and the
 * pulse goes unnoticed. The node therefore reports the SELECT lines at
 * the moment of the pulse (fault_sel in the WLNODE line).
 *
 * The node only changes a pin it drives anyway: there is never a
 * second driver on the line. Inputs are not touched.
 *
 * Without CUBE_FAULT, and on every node but FAULT_NODE, FAULT_HERE is
 * 0 and everything below compiles to nothing.
 */

#if defined(FAULT_EVERY) && defined(FAULT_NODE) && (FAULT_NODE == NODE_ADDRESS)
#define FAULT_HERE 1                  /**< 1: this node injects faults (set by CMake) */
#else
#define FAULT_HERE 0                  /**< 1: this node injects faults (set by CMake) */
#endif

#ifndef FAULT_PULSE_CYCLES
#define FAULT_PULSE_CYCLES 4u         /**< Extra width of the pulse in CPU cycles, beyond the two register writes */
#endif

/**
 * @brief Is a fault due in this slot?
 *
 * @param global Running slot number since the reset; negative in the
 *               lead time.
 * @return true on the injecting node in every FAULT_EVERY-th slot
 *         (slot numbers 0, FAULT_EVERY, 2 * FAULT_EVERY, ...).
 */
static inline bool fault_due(int32_t global)
{
#if FAULT_HERE
    return global >= 0 && (uint32_t) global % FAULT_EVERY == 0u;
#else
    (void) global;
    return false;
#endif
}

/**
 * @brief Moment of the fault in a slot: the middle of the send window.
 *
 * @param w Boundaries of the slot (slot_window()).
 * @return Absolute point in time in us, same time base as w.
 */
static inline uint64_t fault_time(const slot_win_t *w)
{
    return w->send_a + (uint64_t) SLOT_SEND_MS * 1000u / 2u;
}

/**
 * @brief Give the output strobe one extra pulse.
 *
 * Both register values are prepared beforehand, so that the pulse only
 * lasts from one write to the next plus FAULT_PULSE_CYCLES. Interrupts
 * are off for that short time, so that no USB interrupt stretches it.
 *
 * @return The SELECT lines (bit 0 = first output) just before the
 *         pulse; 0 means no packet was under way.
 */
static inline uint32_t fault_pulse(void)
{
    io_rw_32 *const ctrl = &io_bank0_hw->io[PIN_OUT_STROBE].ctrl;
    const uint32_t normal = *ctrl;
    const uint32_t invert =
        (normal & ~IO_BANK0_GPIO0_CTRL_OUTOVER_BITS) |
        ((uint32_t) GPIO_OVERRIDE_INVERT << IO_BANK0_GPIO0_CTRL_OUTOVER_LSB);

    const uint32_t irq = save_and_disable_interrupts();
    const uint32_t sel = (gpio_get_all() >> PIN_SEL_BASE) & 0x7u;

    *ctrl = invert;
    busy_wait_at_least_cycles(FAULT_PULSE_CYCLES);
    *ctrl = normal;

    restore_interrupts(irq);
    return sel;
}

#endif /* FAULT_H */
