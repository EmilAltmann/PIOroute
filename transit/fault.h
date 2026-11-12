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
 * set at that moment -- but only if that receiver is waiting for a
 * strobe right then. Its READY line tells: the input stage holds it
 * high exactly while it waits for the next strobe of a packet. With
 * SELECT set but READY low, the router is still waiting for the
 * receiver, and a pulse goes unnoticed, just as without SELECT.
 *
 * From the moment of the fault on, the node therefore waits up to
 * FAULT_WAIT_US for an output with SELECT and READY both high, and
 * pulses right then. If none comes, it pulses anyway when the time is
 * up, so that every FAULT_EVERY-th slot still gets its pulse. It
 * reports the SELECT lines and whether the receiver was ready
 * (fault_sel, fault_ready in the WLNODE line).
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

#ifndef FAULT_WAIT_US
#define FAULT_WAIT_US 5000u           /**< Longest wait for a ready receiver in us */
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
 * @brief Result of a fault attempt.
 */
typedef struct {
    bool     done;                /**< pulse given */
    uint32_t sel;                 /**< SELECT lines at the pulse (bit 0 = first output) */
    bool     ready;               /**< the selected receiver was waiting for a strobe */
} fault_result_t;

/** Per output: its SELECT and the READY of its receiver as a GPIO mask (fault_init()). */
static uint32_t fault_mask[CUBE_DIMENSIONS];

/**
 * @brief Prepare the pin masks; once, after node_topology().
 *
 * Done beforehand, so that the check right before the pulse costs only
 * a few cycles.
 */
static inline void fault_init(void)
{
    for (uint i = 0; i < CUBE_DIMENSIONS; ++i) {
        fault_mask[i] = (i < output_count)
            ? (1u << (PIN_SEL_BASE + i)) | (1u << LINK_READY(output_dim[i]))
            : 0u;
    }
}

/**
 * @brief Is a selected receiver waiting for a strobe?
 *
 * @param pins All GPIO levels (gpio_get_all()).
 * @return true if for one output both SELECT and the receiver's READY
 *         are high.
 */
static inline bool fault_receiver_ready(uint32_t pins)
{
    for (uint i = 0; i < CUBE_DIMENSIONS; ++i) {
        if (fault_mask[i] && (pins & fault_mask[i]) == fault_mask[i]) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Give the output strobe one extra pulse, once a receiver is ready.
 *
 * Called over and over from the moment of the fault on; fault_init()
 * must have run. Pulses as soon
 * as a selected receiver is waiting for a strobe, or unconditionally
 * once @p force is set (the waiting time is up).
 *
 * Check and pulse happen with interrupts off, so that no USB interrupt
 * comes between them or stretches the pulse. Both register values are
 * prepared beforehand: the pulse lasts from one write to the next plus
 * FAULT_PULSE_CYCLES.
 *
 * @param force Pulse even without a ready receiver.
 * @return done = false if nothing happened (call again).
 */
static inline fault_result_t fault_try(bool force)
{
    io_rw_32 *const ctrl = &io_bank0_hw->io[PIN_OUT_STROBE].ctrl;
    const uint32_t normal = *ctrl;
    const uint32_t invert =
        (normal & ~IO_BANK0_GPIO0_CTRL_OUTOVER_BITS) |
        ((uint32_t) GPIO_OVERRIDE_INVERT << IO_BANK0_GPIO0_CTRL_OUTOVER_LSB);
    fault_result_t r = { false, 0, false };

    const uint32_t irq = save_and_disable_interrupts();
    const uint32_t pins = gpio_get_all();

    r.ready = fault_receiver_ready(pins);
    if (r.ready || force) {
        *ctrl = invert;
        busy_wait_at_least_cycles(FAULT_PULSE_CYCLES);
        *ctrl = normal;
        r.done = true;
        r.sel  = (pins >> PIN_SEL_BASE) & 0x7u;
    }

    restore_interrupts(irq);
    return r;
}

#endif /* FAULT_H */
