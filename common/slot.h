#ifndef SLOT_H
#define SLOT_H

#include <stdint.h>
#include <stdbool.h>

/**
 * @file slot.h
 * @brief Common schedule of all test modes: clock, slots, send window.
 *
 * ============================================================
 * Common schedule of all test modes
 * ============================================================
 *
 * Single-path benchmark, workload and node test share the same
 * clock and the same slots; they only differ in what happens in a
 * slot and how many slots a pass has.
 *
 * ------------------------------------------------------------
 * How 16 boards agree without a control line
 * ------------------------------------------------------------
 *
 * There is no control channel -- but a shared RUN line. All fifteen
 * nodes leave reset at the same moment, and time_us_64() counts from
 * exactly that moment. So every board runs the same clock without a
 * single byte having been transferred.
 *
 * The schedule is pure arithmetic: the clock gives the slot number,
 * the slot number gives the path, and from the path every node knows
 * by itself whether it is sender, receiver or not involved in this
 * slot. The source knows its zero point because it released the RUN
 * line itself.
 *
 * The accuracy is more than sufficient: the boards start together
 * within a few microseconds, and the crystals drift against each
 * other by about 100 ppm -- that is 0.1 ms per second. The quiet
 * windows below are 500 ms wide, which carries around 40 minutes of
 * continuous running.
 *
 * ------------------------------------------------------------
 * Layout of a slot
 * ------------------------------------------------------------
 *
 *   |<-- START -->|<------ send -------->|<---- GUARD ---->|
 *   0            100                    1600              2000 ms
 *
 * START   All nodes set up their state machines anew. This is the
 *         decisive difference to the earlier continuous run: there,
 *         one stuck node poisoned everything measured after it.
 *         Here EVERY slot begins with a provably empty network, and
 *         because nobody sends in this window, the rearm is safe.
 *
 * send    The sender of this slot injects as fast as it can. This is
 *         the measurement window.
 *
 * GUARD   The sender is silent, the network drains. Without this
 *         window late packets would be counted towards the next
 *         slot.
 *
 */

#ifndef SLOT_MS
#define SLOT_MS        2000u          /**< Length of a slot in ms */
#endif

#ifndef SLOT_START_MS
#define SLOT_START_MS   100u          /**< Rearm at the start of the slot in ms */
#endif

#ifndef SLOT_GUARD_MS
#define SLOT_GUARD_MS   400u          /**< Quiet time at the end of the slot in ms */
#endif

/*
 * Lead time after reset before slot 0 begins.
 *
 * It is not the boards that need it -- they are ready after 1.5 s --
 * but the HOST: fifteen CDC devices re-enumerate, and it takes
 * seconds until logging is attached to all of them again. If chosen
 * too short, the same first slots are reproducibly missing.
 */
#ifndef SLOT_EPOCH_MS
#define SLOT_EPOCH_MS  8000u          /**< Lead time after reset until slot 0 in ms */
#endif

#define SLOT_SEND_MS   (SLOT_MS - SLOT_START_MS - SLOT_GUARD_MS)  /**< Send window per slot in ms */

/*
 * Rearm at every slot boundary (1, default) or only at the end of the
 * lead time after a cube reset (0, CMake option CUBE_REARM=OFF).
 *
 * The rearm cleans up whatever a fault left behind -- a shifted
 * framing, a state machine waiting for a strobe that never comes. With
 * 0 the state machines run on across slot boundaries, and the
 * measurement shows whether a fault stays within its slot or carries
 * over into the next one.
 *
 * The rearm at the end of the lead time stays in either case: the
 * boards do not boot at exactly the same moment, and a board setting
 * up its pins can send glitches into a neighbour that is already
 * running. Those are start-up artefacts, not behaviour in operation.
 */
#ifndef SLOT_REARM
#define SLOT_REARM 1                  /**< 1: rearm every slot, 0: only after the lead time (set by CMake) */
#endif

/* ------------------------------------------------------------ */
/* Where are we?                                                 */
/* ------------------------------------------------------------ */

/**
 * @brief Position in the slot sequence.
 */
typedef struct {
    int32_t  global;        /**< running slot number, -1 = lead time */
    uint16_t slot;          /**< global % slots per pass */
    uint16_t pass;          /**< global / slots per pass */
} slot_pos_t;

/**
 * @brief Slot position at a point in time.
 *
 * Measured from the zero point of the clock: for the nodes that is the
 * reset, for the source the release of the RUN line.
 *
 * @param t_us   Time in us since the zero point.
 * @param nslots Number of slots per pass (depends on the test mode).
 * @param p      Destination; during the lead time before slot 0
 *               p->global = -1.
 */
static inline void slot_pos(uint64_t t_us, uint nslots, slot_pos_t *p)
{
    const uint64_t ms = t_us / 1000u;

    if (ms < SLOT_EPOCH_MS) {
        p->global = -1;
        p->slot   = 0;
        p->pass   = 0;
        return;
    }

    const uint64_t g = (ms - SLOT_EPOCH_MS) / SLOT_MS;

    p->global = (int32_t) g;
    p->slot   = (uint16_t) (g % nslots);
    p->pass   = (uint16_t) (g / nslots);
}

/* ------------------------------------------------------------ */
/* Slot boundaries as absolute points in time                    */
/* ------------------------------------------------------------ */

/*
 * slot_pos() divides by 64 bits, and the Cortex-M0+ has no divider --
 * in the send loop that would be several hundred cycles per packet.
 * The boundaries are therefore computed once per slot; the loop then
 * only does a comparison.
 *
 * t0 is the zero point of the NODE CLOCK. On the nodes it is 0
 * (time_us_64() counts from reset); the source sets it to the moment
 * it released the RUN line.
 */

/**
 * @brief Boundaries of a slot as absolute points in time in us.
 */
typedef struct {
    uint64_t end;           /**< end of the slot = rearm */
    uint64_t send_a;        /**< start of the send window */
    uint64_t send_b;        /**< end of the send window */
    uint32_t begin32;       /**< slot start, lower 32 bits (diagnostic times) */
} slot_win_t;

/**
 * @brief Boundaries of a slot as absolute points in time.
 *
 * @param t0     Zero point of the node clock in the caller's time base
 *               (nodes: 0, source: moment RUN was released).
 * @param global Slot number; -1 gives the end of the lead time.
 * @param w      Destination.
 */
static inline void slot_window(uint64_t t0, int32_t global, slot_win_t *w)
{
    const uint64_t epoch = t0 + (uint64_t) SLOT_EPOCH_MS * 1000u;

    w->end = (global < 0) ? epoch
                          : epoch + ((uint64_t) global + 1u) *
                                    ((uint64_t) SLOT_MS * 1000u);
    w->send_a  = w->end - (uint64_t) (SLOT_SEND_MS + SLOT_GUARD_MS) * 1000u;
    w->send_b  = w->end - (uint64_t) SLOT_GUARD_MS * 1000u;
    w->begin32 = (uint32_t) (w->end - (uint64_t) SLOT_MS * 1000u);
}

/**
 * @brief Is a point in time inside the send window of the slot?
 *
 * @param w Boundaries of the slot (slot_window()).
 * @param t Point in time, same time base as w.
 * @return true between send_a (inclusive) and send_b.
 */
static inline bool slot_sending(const slot_win_t *w, uint64_t t)
{
    return t >= w->send_a && t < w->send_b;
}

/**
 * @brief Should the state machines be rearmed at this slot boundary?
 *
 * Called at every slot boundary, before the number of the new slot is
 * taken over. A negative number means the slot that just ended was
 * none: the boundary ends the lead time after start or reset (see
 * ::SLOT_REARM).
 *
 * @param prev Number of the slot that just ended; negative before slot 0.
 * @return true with ::SLOT_REARM 1 always, with 0 only at the end of
 *         the lead time.
 */
static inline bool slot_rearm_due(int32_t prev)
{
    return SLOT_REARM || prev < 0;
}

#endif /* SLOT_H */
