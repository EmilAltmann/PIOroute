#ifndef BENCH_H
#define BENCH_H

#include <stdint.h>
#include <stdbool.h>

#include "packet.h"
#include "slot.h"

/**
 * @file bench.h
 * @brief Single-path benchmark: enumeration of the 152 paths and packet building.
 *
 * ============================================================
 * Single-path benchmark of the directed 4D hypercube
 * ============================================================
 *
 * EVERY directed path of the cube is measured on its own, without
 * interference from other streams. A path is a start node plus an
 * ORDER of dimensions -- because 0001 -> 0011 -> 0111 and
 * 0001 -> 0101 -> 0111 connect the same nodes over different edges
 * and are therefore different objects of measurement.
 *
 *   start node   free dimensions m     paths (ordered tuples)
 *   0000         4                     4 + 12 + 24 + 24  =  64
 *   each 1 bit   3                     3 +  6 +  6       =  15   (x4)
 *   each 2 bits  2                     2 +  2            =   4   (x6)
 *   each 3 bits  1                     1                 =   1   (x4)
 *   1111         0                                           0
 *                                                        ------
 *                                                          152
 *
 * This includes the 24 routes source -> sink and all node-to-node
 * routes. Each of the 32 edges occurs.
 *
 * ------------------------------------------------------------
 * What the packet carries
 * ------------------------------------------------------------
 *
 *   [T0:2][T1:2][T2:2][T3:2][MARKER:4][COUNTER:20]
 *
 * ALWAYS four token slots, regardless of the path length. So the
 * payload sits at the same place in injected and source packets, and
 * the receiver computes the shift from the path instead of taking it
 * from a translation switch.
 *
 * MARKER is the ADDRESS OF THE SENDER. So every packet says where it
 * came from -- a node that picks up foreign traffic shows up
 * immediately, instead of having to be hunted down through chains of
 * circumstantial evidence as before.
 *
 * COUNTER starts at zero in every slot. This gives the receiver three
 * quantities for free:
 *
 *   received   = number of packets counted
 *   sent       = largest counter seen + 1
 *   loss       = difference
 *
 * A plain packet counter could not tell losses from a slow sender.
 */

/** Number of paths; bench_count() checks it at startup. */
#define BENCH_PATHS 152u

/* ------------------------------------------------------------ */
/* One path                                                      */
/* ------------------------------------------------------------ */

/**
 * @brief A directed path: start node plus sequence of dimensions.
 */
typedef struct {
    uint8_t start;          /**< start node */
    uint8_t target;         /**< target node */
    uint8_t hops;           /**< number of edges, 1..4 */
    uint8_t dim[4];         /**< sequence of dimensions */
    uint8_t node[5];        /**< node[0]=start ... node[hops]=target */
    uint8_t token[4];       /**< routing tokens, slot 0..3 */
    uint8_t tokens_used;    /**< how many slots are occupied */
} bench_path_t;

/**
 * @brief Free dimensions of an address, ascending.
 *
 * @param addr Address.
 * @param pool Destination, room for ::CUBE_DIMENSIONS entries.
 * @return Number of free dimensions (bits that are 0).
 */
static inline uint bench_free_dims(uint addr, uint8_t *pool)
{
    uint m = 0;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        if (((addr >> d) & 1u) == 0u) {
            pool[m++] = (uint8_t) d;
        }
    }

    return m;
}

/**
 * @brief Number of ordered k-tuples from m elements.
 *
 * @param m Size of the selection.
 * @param k Length of the tuples.
 * @return m * (m-1) * ... * (m-k+1).
 */
static inline uint bench_perm_count(uint m, uint k)
{
    uint n = 1;

    for (uint i = 0; i < k; ++i) {
        n *= (m - i);
    }

    return n;
}

/**
 * @brief The rank-th ordered k-tuple from pool[0..m-1].
 *
 * Mixed radix: the first digit picks from m elements, the second from
 * the remaining m-1 and so on. Whatever is picked is removed from the
 * work list so that no dimension occurs twice.
 *
 * @param m    Size of the selection.
 * @param k    Length of the tuple.
 * @param rank Rank 0 .. bench_perm_count(m, k) - 1.
 * @param pool Selection.
 * @param out  Destination, k entries.
 */
static inline void bench_tuple(
    uint m, uint k, uint rank, const uint8_t *pool, uint8_t *out
) {
    uint8_t work[CUBE_DIMENSIONS];
    uint left = m;

    for (uint i = 0; i < m; ++i) {
        work[i] = pool[i];
    }

    for (uint i = 0; i < k; ++i) {
        const uint sel = rank % left;

        rank /= left;
        out[i] = work[sel];

        for (uint j = sel; j + 1u < left; ++j) {
            work[j] = work[j + 1u];
        }

        left--;
    }
}

/**
 * @brief Path number index.
 *
 * Order: start node ascending, within it path length ascending, within
 * that the tuples by rank. The analysis (tools/analyze_bench.py)
 * rebuilds the same enumeration independently.
 *
 * @param index Slot in the pass, 0 .. ::BENCH_PATHS - 1.
 * @param p     Destination.
 * @return false if index is out of range.
 */
static inline bool bench_path_at(uint index, bench_path_t *p)
{
    for (uint a = 0; a < 16u; ++a) {
        uint8_t pool[CUBE_DIMENSIONS];
        const uint m = bench_free_dims(a, pool);

        for (uint k = 1u; k <= m; ++k) {
            const uint n = bench_perm_count(m, k);

            if (index >= n) {
                index -= n;
                continue;
            }

            p->start = (uint8_t) a;
            p->hops  = (uint8_t) k;

            bench_tuple(m, k, index, pool, p->dim);

            /*
             * Node sequence and tokens in one go. Tokens are
             * node-relative, so they depend on the node IN FRONT OF
             * the edge.
             */
            uint addr = a;
            p->node[0] = (uint8_t) a;

            for (uint h = 0; h < k; ++h) {
                p->token[h] = (uint8_t) token_for(addr, p->dim[h]);
                addr |= 1u << p->dim[h];
                p->node[h + 1u] = (uint8_t) addr;
            }

            p->target = (uint8_t) addr;

            /*
             * The sink has no router -- it consumes no token. Every
             * other target needs one that points to LOCAL.
             */
            if (addr == SINK_ADDRESS) {
                p->tokens_used = (uint8_t) k;
            } else {
                p->token[k] = (uint8_t) local_token(addr);
                p->tokens_used = (uint8_t) (k + 1u);
            }

            for (uint i = p->tokens_used; i < CUBE_DIMENSIONS; ++i) {
                p->token[i] = 0u;
            }

            return true;
        }
    }

    return false;
}

/**
 * @brief Counts all paths; only for the self-check at startup.
 *
 * @return Number of paths, must equal ::BENCH_PATHS.
 */
static inline uint bench_count(void)
{
    uint total = 0;

    for (uint a = 0; a < 16u; ++a) {
        uint8_t pool[CUBE_DIMENSIONS];
        const uint m = bench_free_dims(a, pool);

        for (uint k = 1u; k <= m; ++k) {
            total += bench_perm_count(m, k);
        }
    }

    return total;
}

/**
 * @brief How many UNCONSUMED token slots still precede the payload at
 *        the receiver?
 *
 * Every node consumes two bits and appends two zeros at the back; the
 * payload thus moves forward by one slot per hop. Packets are always
 * built with four slots.
 *
 * @param p Path.
 * @return Number of token slots in front of the payload.
 */
static inline uint bench_lead_slots(const bench_path_t *p)
{
    return CUBE_DIMENSIONS - p->tokens_used;
}

/**
 * @brief Bit position of the payload at the receiver.
 *
 * @param p Path.
 * @return Shift in bits.
 */
static inline uint bench_payload_shift(const bench_path_t *p)
{
    return TOKEN_BITS * bench_lead_slots(p);
}

/**
 * @brief Build a packet: four token slots, then the payload.
 *
 * Applies to the source as well as to the injector. The source
 * consumes token 0 in software and shifts the word right by
 * TOKEN_BITS; the injector puts the word unchanged on the internal
 * link, where its own router consumes token 0. Both lead to the same
 * bit pattern behind the first node.
 *
 * @param p       Path.
 * @param payload Payload, ::PAYLOAD_BITS bits (bench_payload()).
 * @return Packet word, to be sent LSB first.
 */
static inline uint32_t bench_build(
    const bench_path_t *p, uint32_t payload
) {
    uint32_t word = 0;

    for (uint i = 0; i < CUBE_DIMENSIONS; ++i) {
        word |= reverse_token(p->token[i]) << (TOKEN_BITS * i);
    }

    return word | ((payload & ((1u << PAYLOAD_BITS) - 1u))
                   << (TOKEN_BITS * CUBE_DIMENSIONS));
}

/**
 * @brief Payload: marker = sender address, then the slot counter.
 *
 * @param sender Address of the sender.
 * @param seq    Running number in the slot, 20 bits.
 * @return Payload with [MARKER:4][COUNTER:20].
 */
static inline uint32_t bench_payload(uint sender, uint32_t seq)
{
    return ((sender & 0xfu) << 20) | (seq & 0x0fffffu);
}

/* ------------------------------------------------------------ */
/* Output                                                        */
/* ------------------------------------------------------------ */

/**
 * @brief Path as text, e.g. "0000>0010>0011".
 *
 * @param p   Path.
 * @param buf Destination, at least 5*(4+1) characters.
 */
static inline void bench_path_str(const bench_path_t *p, char *buf)
{
    for (uint h = 0; h <= p->hops; ++h) {
        if (h) {
            *buf++ = '>';
        }
        addr_str(p->node[h], buf);
        buf += CUBE_DIMENSIONS;
    }
    *buf = '\0';
}

#endif /* BENCH_H */
