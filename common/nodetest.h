#ifndef NODETEST_H
#define NODETEST_H

#include <stdint.h>
#include <stdbool.h>

#include "packet.h"
#include "workload.h"   /* wl_template, wl_popcount */

/**
 * @file nodetest.h
 * @brief Node test: configurations, feed and egress routes, payload.
 *
 * ============================================================
 * Node test: checking a single node under full load
 * ============================================================
 *
 * One device under test (DUT) X. Each of its inputs gets its own feed
 * stream from the source, all at the same time and as fast as
 * possible. X delivers an adjustable share locally, forwards the rest
 * round-robin over ALL its outputs to the sink and, if requested,
 * injects packets itself.
 *
 * ------------------------------------------------------------
 * Why only X is loaded
 * ------------------------------------------------------------
 *
 * The feed routes are node-disjoint and start on different outputs
 * of the source -- the classic cyclic construction in the hypercube:
 * if X has the bits b0 < b1 < b2, the stream for input b0 runs over
 * b1, b2 and then b0 into X, the one for b1 over b2, b0, b1 and so
 * on. Every node on the way thus carries exactly ONE stream and is
 * far below its limit. The same holds for the routes from X to the
 * sink, over the zero bits. Feeds (subsets of X) and egress routes
 * (supersets) cannot touch each other.
 *
 * So whatever goes wrong goes wrong at X -- or on one of the edges
 * directly attached to X.
 *
 * ------------------------------------------------------------
 * Slot plan
 * ------------------------------------------------------------
 *
 * Per DUT:        inputs        each on its own, then all together
 *               x local share   0 %, 50 %, 100 %
 *               x inject        off, on
 *
 * The comparison "each on its own versus all together" is the core:
 * a single input was always clean in the single-path benchmark, the
 * workload only failed with simultaneity.
 *
 * NT_DUT selects the DUT (address 1..14); 0 tests all fourteen
 * transit nodes one after the other.
 *
 * ------------------------------------------------------------
 * Payload
 * ------------------------------------------------------------
 *
 *   [KIND:2][INPUT:2][OUTPUT:2][NUMBER:18]
 *
 *   KIND 0  delivered locally at X    (INPUT applies)
 *   KIND 1  through X to the sink     (INPUT and OUTPUT apply)
 *   KIND 2  injected by X             (OUTPUT applies)
 *
 * INPUT and OUTPUT are dimensions. Every stream has its own running
 * number; 18 bits are enough for 262 000 packets per slot and stream,
 * more than a link carries in 1.5 s.
 */

#ifndef NT_DUT
#define NT_DUT 0u                     /**< DUT (address 1..14), 0 = all one after the other (set by CMake) */
#endif

#define NT_KIND_LOCAL   0u            /**< Stream: delivered locally at the DUT */
#define NT_KIND_FORWARD 1u            /**< Stream: through the DUT to the sink */
#define NT_KIND_INJECT  2u            /**< Stream: injected by the DUT */

#define NT_SEQ_MASK 0x3ffffu          /**< Mask of the running number, 18 bits */
#define NT_STREAMS  64u               /**< Number of possible streams (6 bits) */

static const uint8_t nt_local_pct[3] = { 0u, 50u, 100u };  /**< Local shares of the slots in percent */

/**
 * @brief Configuration of a node test slot.
 */
typedef struct {
    uint8_t dut;        /**< DUT */
    uint8_t inmask;     /**< active inputs, as dimension bits */
    uint8_t local_pct;  /**< share of feed packets delivered locally */
    uint8_t inject;     /**< does X inject itself? */
} nt_cfg_t;

/**
 * @brief Number of a stream.
 *
 * @param kind NT_KIND_LOCAL, NT_KIND_FORWARD or NT_KIND_INJECT.
 * @param in   Input dimension at the DUT (local, forward).
 * @param out  Output dimension at the DUT (forward, injected).
 * @return Stream 0 .. NT_STREAMS - 1 = [KIND:2][INPUT:2][OUTPUT:2].
 */
static inline uint nt_stream(uint kind, uint in, uint out)
{
    return (kind << 4) | ((in & 3u) << 2) | (out & 3u);
}

/**
 * @brief Payload of a node test packet.
 *
 * @param stream Stream (nt_stream()).
 * @param seq    Running number in the stream, 18 bits.
 * @return [STREAM:6][NUMBER:18].
 */
static inline uint32_t nt_payload(uint stream, uint32_t seq)
{
    return ((stream & 63u) << 18) | (seq & NT_SEQ_MASK);
}

/**
 * @brief Set or free bits of an address, ascending.
 *
 * @param x   Address.
 * @param set true: set bits (inputs), false: free bits (outputs).
 * @param out Destination, ::CUBE_DIMENSIONS entries.
 * @return Count.
 */
static inline uint nt_bits(uint x, bool set, uint8_t *out)
{
    uint n = 0;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        if ((((x >> d) & 1u) != 0u) == set) {
            out[n++] = (uint8_t) d;
        }
    }

    return n;
}

/**
 * @brief How many input masks a node gets.
 *
 * @param x DUT.
 * @return Each input on its own, plus all together (if more than one).
 */
static inline uint nt_mask_count(uint x)
{
    const uint k = wl_popcount(x);
    return k > 1u ? k + 1u : k;
}

/**
 * @brief Number of slots of a DUT.
 *
 * @param x DUT.
 * @return Input masks x 3 local shares x 2 (inject off/on).
 */
static inline uint nt_cfg_count(uint x)
{
    return nt_mask_count(x) * 3u * 2u;
}

/**
 * @brief First DUT of the pass.
 *
 * @return NT_DUT, or 1 if all fourteen are tested.
 */
static inline uint nt_first_dut(void) { return NT_DUT ? NT_DUT : 1u; }
/**
 * @brief Last DUT of the pass.
 *
 * @return NT_DUT, or 14 if all fourteen are tested.
 */
static inline uint nt_last_dut(void)  { return NT_DUT ? NT_DUT : 14u; }

/**
 * @brief Slots per pass.
 *
 * @return Sum of nt_cfg_count() over all DUTs.
 */
static inline uint nt_slots(void)
{
    uint n = 0;

    for (uint x = nt_first_dut(); x <= nt_last_dut(); ++x) {
        n += nt_cfg_count(x);
    }

    return n;
}

/**
 * @brief Configuration of a slot.
 *
 * @param slot Slot in the pass.
 * @param c    Destination; if slot is out of range, everything is 0.
 */
static inline void nt_cfg_at(uint slot, nt_cfg_t *c)
{
    for (uint x = nt_first_dut(); x <= nt_last_dut(); ++x) {
        const uint n = nt_cfg_count(x);

        if (slot >= n) {
            slot -= n;
            continue;
        }

        uint8_t in[CUBE_DIMENSIONS];
        const uint k = nt_bits(x, true, in);
        const uint m = slot / 6u;            /* mask index */
        const uint r = slot % 6u;

        c->dut       = (uint8_t) x;
        c->inmask    = (uint8_t) (m < k ? (1u << in[m]) : x);
        c->local_pct = nt_local_pct[r / 2u];
        c->inject    = (uint8_t) (r % 2u);
        return;
    }

    c->dut = 0; c->inmask = 0; c->local_pct = 0; c->inject = 0;
}

/**
 * @brief Feed route for input d of X.
 *
 * Dimension sequence 0000 -> X whose LAST edge is d.
 *
 * @param x    DUT.
 * @param d    Input dimension of x.
 * @param dims Destination, 4 entries.
 * @return Hop count, popcount(x).
 */
static inline uint nt_feed_dims(uint x, uint d, uint8_t *dims)
{
    uint8_t b[CUBE_DIMENSIONS];
    const uint k = nt_bits(x, true, b);
    uint i = 0;

    while (b[i] != d) {
        i++;
    }

    for (uint h = 0; h < k; ++h) {
        dims[h] = b[(i + 1u + h) % k];
    }

    return k;
}

/**
 * @brief Egress route over output o of X.
 *
 * Dimension sequence X -> 1111 whose FIRST edge is o.
 *
 * @param x    DUT.
 * @param o    Output dimension of x.
 * @param dims Destination, 4 entries.
 * @return Hop count, 4 - popcount(x).
 */
static inline uint nt_egress_dims(uint x, uint o, uint8_t *dims)
{
    uint8_t z[CUBE_DIMENSIONS];
    const uint m = nt_bits(x, false, z);
    uint j = 0;

    while (z[j] != o) {
        j++;
    }

    for (uint h = 0; h < m; ++h) {
        dims[h] = z[(j + h) % m];
    }

    return m;
}

/**
 * @brief On which sink input the egress over o arrives.
 *
 * @param x DUT.
 * @param o Output dimension of x.
 * @return Dimension of the last edge.
 */
static inline uint nt_sink_dim(uint x, uint o)
{
    uint8_t dims[CUBE_DIMENSIONS];
    const uint m = nt_egress_dims(x, o, dims);
    return dims[m - 1u];
}

#endif /* NODETEST_H */
