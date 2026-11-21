#ifndef WORKLOAD_H
#define WORKLOAD_H

#include <stdint.h>
#include <stdbool.h>

#include "packet.h"

/**
 * @file workload.h
 * @brief Workload: load levels, routing strategies, compact packets.
 *
 * ============================================================
 * Workload: request -> response
 * ============================================================
 *
 * A distributed system in miniature. The source is the client: it
 * sends requests to randomly chosen transit nodes. Every node that
 * receives a request responds to the sink after a random processing
 * time -- the collector, as in scatter/gather or MapReduce.
 *
 * So finally what injection was built for actually happens: fifteen
 * nodes send AT THE SAME TIME. At every node, responses compete with
 * passing requests and with the responses of other nodes for the
 * internal link -- real arbitration under load instead of a single
 * stream.
 *
 * One property of the directed cube makes the arithmetic pleasant:
 * request (0000 -> X, popcount(X) hops) and response (X -> 1111,
 * 4 - popcount(X) hops) together ALWAYS make exactly four edges.
 * Every transaction costs the network the same, no matter which node
 * it hits.
 *
 * ------------------------------------------------------------
 * What is measured
 * ------------------------------------------------------------
 *
 * Every slot runs a fixed offered load (requests per second, Poisson
 * distributed) with one of two routing strategies. Across all slots
 * the classic curve emerges: carried over offered load, and where it
 * bends is the bottleneck.
 *
 * Triple bookkeeping per node and slot:
 *
 *   source   how many requests went to X
 *   X        how many arrived, how many were answered
 *   sink     how many responses from X arrived
 *
 * The response carries the sequence number of the request back. A
 * gapless sequence at the sink thus proves the WHOLE round trip, not
 * just the last leg.
 *
 * Also measured is how long a due response had to wait at the node
 * for the injector. That is the backlog of the network, seen from
 * where it arises -- and unlike an end-to-end latency it needs no
 * clock of another board.
 */

/* ------------------------------------------------------------ */
/* Slot plan                                                     */
/* ------------------------------------------------------------ */

/*
 * Offered load in requests per second; 0 = as fast as possible.
 *
 * Two plans: the default with 12 coarse levels, and with WL_CURVE
 * (CUBE_WL_CURVE) a fine one for load curves -- 1000/s steps up to
 * WL_CURVE_FINE_MAX, 10000/s steps up to WL_CURVE_COARSE_MAX, then
 * as fast as possible.
 */
#ifndef WL_CURVE
#define WL_CURVE 0                    /**< 1: fine level plan for load curves (set by CMake) */
#endif
#define WL_LEVELS_DEFAULT 12u         /**< Number of load levels, default plan */
#define WL_CURVE_FINE_STEP 1000u      /**< Curve: step up to WL_CURVE_FINE_MAX in requests/s */
#define WL_CURVE_FINE_MAX 150000u     /**< Curve: last level of the fine steps */
#define WL_CURVE_COARSE_STEP 10000u   /**< Curve: step above WL_CURVE_FINE_MAX */
#define WL_CURVE_COARSE_MAX 580000u   /**< Curve: last level of the coarse steps */
/** Number of fine levels of the curve plan */
#define WL_CURVE_FINE (WL_CURVE_FINE_MAX / WL_CURVE_FINE_STEP)
/** Number of coarse levels of the curve plan */
#define WL_CURVE_COARSE \
    ((WL_CURVE_COARSE_MAX - WL_CURVE_FINE_MAX) / WL_CURVE_COARSE_STEP)
/** Number of load levels, curve plan (fine + coarse + max) */
#define WL_LEVELS_CURVE (WL_CURVE_FINE + WL_CURVE_COARSE + 1u)

#if WL_CURVE
#define WL_LEVELS WL_LEVELS_CURVE     /**< Number of load levels */
#else
#define WL_LEVELS WL_LEVELS_DEFAULT   /**< Number of load levels */
#endif

/** Offered load per level of the default plan in requests/s; 0 = max */
static const uint32_t wl_rate_default[WL_LEVELS_DEFAULT] = {
     10000u,  20000u,  40000u,  60000u,  80000u, 100000u,
    120000u, 140000u, 160000u, 200000u, 250000u,       0u
};

/**
 * @brief Offered load of a level.
 *
 * @param level Level 0 .. WL_LEVELS - 1.
 * @return Requests per second; 0 = as fast as possible.
 */
static inline uint32_t wl_rate(uint level)
{
    if (!WL_CURVE) {
        return wl_rate_default[level];
    }
    if (level < WL_CURVE_FINE) {
        return (level + 1u) * WL_CURVE_FINE_STEP;
    }
    if (level < WL_CURVE_FINE + WL_CURVE_COARSE) {
        return WL_CURVE_FINE_MAX
               + (level - WL_CURVE_FINE + 1u) * WL_CURVE_COARSE_STEP;
    }
    return 0u;
}

/**
 * Routing strategies.
 *
 *   0  e-cube (dimension order): set bits in ascending order. The
 *      textbook standard, no table, no coordination.
 *
 *   1  balanced: a static table that spreads the expected load over
 *      edges and routers (the model in tools/analyze_workload.py
 *      recomputes it). With e-cube, 0000->0001 and 0111 carry half
 *      of all traffic; here it is spread out.
 */
#define WL_STRATEGIES 2u

#define WL_SLOTS (WL_LEVELS * WL_STRATEGIES)  /**< Slots per pass */

/*
 * Levels and strategies interleaved, not one after the other: if
 * e-cube ran completely first and then the table, any drift over the
 * run time would hide unnoticed in the comparison.
 */
/*
 * Narrowing down (debugging):
 *
 *   WL_TARGET_MASK  which nodes receive requests, as a bit mask over
 *                   the address. 0x7FFE = all fourteen.
 *   WL_ECUBE_ONLY   both slots of a level run e-cube.
 *
 * With e-cube and targets only in the lower half (0x00FE) logically
 * NOTHING runs over the upper half: requests stay within subsets of
 * their target, and responses set bit 3 only on the last edge
 * 0111 -> 1111. A node like 1110 then has no reason at all to
 * receive anything.
 */
#ifndef WL_TARGET_MASK
#define WL_TARGET_MASK 0x7FFEu        /**< Request targets as a bit mask (set by CMake) */
#endif
#ifndef WL_ECUBE_ONLY
#define WL_ECUBE_ONLY 0               /**< 1: all slots e-cube (set by CMake) */
#endif
/* Counterpart: both slots of a level run the balanced table. */
#ifndef WL_BALANCED_ONLY
#define WL_BALANCED_ONLY 0            /**< 1: all slots balanced (set by CMake) */
#endif

/**
 * @brief Load level of a slot.
 *
 * @param slot Slot in the pass.
 * @return Level for wl_rate().
 */
static inline uint wl_level(uint slot)    { return slot / WL_STRATEGIES; }
/**
 * @brief Routing strategy of a slot.
 *
 * Levels and strategies alternate; WL_ECUBE_ONLY or WL_BALANCED_ONLY
 * pin them.
 *
 * @param slot Slot in the pass.
 * @return 0 = e-cube, 1 = balanced table.
 */
static inline uint wl_strategy(uint slot)
{
    if (WL_ECUBE_ONLY)    return 0u;
    if (WL_BALANCED_ONLY) return 1u;
    return slot % WL_STRATEGIES;
}

/*
 * Processing time of a node: uniform 0..WL_DELAY_MAX_US.
 *
 * Responses leave the node in the order of the requests -- a response
 * whose time would expire earlier waits for its predecessor. This
 * matches a node that works through its jobs in order, and keeps the
 * sequence at the sink strictly checkable.
 */
#ifndef WL_DELAY_MAX_US
#define WL_DELAY_MAX_US 100u          /**< longest processing time per request in us */
#endif

/** Slots for open requests per node. Power of two. */
#define WL_QUEUE 256u

/* ------------------------------------------------------------ */
/* Routes                                                        */
/* ------------------------------------------------------------ */

/*
 * Balanced table, dimension sequence per node.
 *
 * Generated by local search over all path choices with the goal of
 * relieving the most heavily loaded resource as much as possible.
 * Model (capacities from the single-path benchmark):
 *
 *   e-cube        156 000 transactions/s, bottleneck edge 0000>0001
 *   balanced      273 000 transactions/s, bottleneck the outputs of
 *                 the source itself -- the inside of the network is
 *                 then no longer the limiting part
 *
 * The format is deliberately line by line: the analysis reads the
 * table from this file instead of keeping a copy.
 */
/** Balanced routes of the requests: dimension sequence per target */
static const uint8_t wl_bal_req[16][4] = {   /* WL_TABLE_REQUEST */
    { 0, 0, 0, 0 },   /* 0000 */
    { 0, 0, 0, 0 },   /* 0001 */
    { 1, 0, 0, 0 },   /* 0010 */
    { 0, 1, 0, 0 },   /* 0011 */
    { 2, 0, 0, 0 },   /* 0100 */
    { 0, 2, 0, 0 },   /* 0101 */
    { 1, 2, 0, 0 },   /* 0110 */
    { 2, 1, 0, 0 },   /* 0111 */
    { 3, 0, 0, 0 },   /* 1000 */
    { 3, 0, 0, 0 },   /* 1001 */
    { 3, 1, 0, 0 },   /* 1010 */
    { 1, 3, 0, 0 },   /* 1011 */
    { 3, 2, 0, 0 },   /* 1100 */
    { 2, 0, 3, 0 },   /* 1101 */
    { 1, 2, 3, 0 },   /* 1110 */
    { 0, 0, 0, 0 },   /* 1111 */
};

/** Balanced routes of the responses: dimension sequence per node */
static const uint8_t wl_bal_resp[16][4] = {  /* WL_TABLE_RESPONSE */
    { 0, 0, 0, 0 },   /* 0000 */
    { 2, 1, 3, 0 },   /* 0001 */
    { 3, 0, 2, 0 },   /* 0010 */
    { 3, 2, 0, 0 },   /* 0011 */
    { 1, 3, 0, 0 },   /* 0100 */
    { 3, 1, 0, 0 },   /* 0101 */
    { 0, 3, 0, 0 },   /* 0110 */
    { 3, 0, 0, 0 },   /* 0111 */
    { 1, 2, 0, 0 },   /* 1000 */
    { 1, 2, 0, 0 },   /* 1001 */
    { 2, 0, 0, 0 },   /* 1010 */
    { 2, 0, 0, 0 },   /* 1011 */
    { 0, 1, 0, 0 },   /* 1100 */
    { 1, 0, 0, 0 },   /* 1101 */
    { 0, 0, 0, 0 },   /* 1110 */
    { 0, 0, 0, 0 },   /* 1111 */
};

/*
 * ------------------------------------------------------------
 * Symmetry test: rotating the dimensions
 * ------------------------------------------------------------
 *
 * Every renaming of the dimensions is a symmetry of the directed
 * cube: 0000 stays the source, 1111 stays the sink, edges stay edges.
 * WL_ROT = r renames dimension d to (d + r) mod 4 -- node x becomes
 * x rotated left by r bits. With r = 3, 1110 becomes 0111.
 *
 * Routes, tokens and source links are rotated along; the choice of
 * targets is uniform anyway. Every node thus gets exactly the load
 * its preimage had before. If an error moves along, it lies in the
 * traffic pattern or the code; if it stays put, it is tied to the
 * position in the setup.
 */
#ifndef WL_ROT
#define WL_ROT 0u                     /**< Rotation of the dimensions, 0..3 (set by CMake) */
#endif

/**
 * @brief Rotate an address left by r bits (4 bits wide).
 *
 * @param x Address.
 * @param r Rotation, 0..3 (taken modulo 4).
 * @return Rotated address.
 */
static inline uint wl_rotl(uint x, uint r)
{
    r &= 3u;
    return r ? (((x << r) | (x >> (4u - r))) & 0xfu) : x;
}

/**
 * @brief Number of set bits of an address.
 *
 * @param x Address.
 * @return 0..4.
 */
static inline uint wl_popcount(uint x)
{
    uint n = 0;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        n += (x >> d) & 1u;
    }

    return n;
}

/**
 * @brief Route of a request 0000 -> x, without rotation.
 *
 * @param strategy 0 = e-cube, 1 = balanced table.
 * @param x        Target node.
 * @param dims     Destination for the dimension sequence, 4 entries.
 * @return Hop count, always popcount(x).
 */
static inline uint wl_request_dims_base(uint strategy, uint x, uint8_t *dims)
{
    const uint k = wl_popcount(x);

    if (strategy == 0u) {
        uint n = 0;
        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            if ((x >> d) & 1u) {
                dims[n++] = (uint8_t) d;
            }
        }
    } else {
        for (uint i = 0; i < k; ++i) {
            dims[i] = wl_bal_req[x][i];
        }
    }

    return k;
}

/**
 * @brief Route of a response x -> 1111, without rotation.
 *
 * @param strategy 0 = e-cube, 1 = balanced table.
 * @param x        Responding node.
 * @param dims     Destination for the dimension sequence, 4 entries.
 * @return Hop count, always 4 - popcount(x).
 */
static inline uint wl_response_dims_base(uint strategy, uint x, uint8_t *dims)
{
    const uint k = CUBE_DIMENSIONS - wl_popcount(x);

    if (strategy == 0u) {
        uint n = 0;
        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            if (((x >> d) & 1u) == 0u) {
                dims[n++] = (uint8_t) d;
            }
        }
    } else {
        for (uint i = 0; i < k; ++i) {
            dims[i] = wl_bal_resp[x][i];
        }
    }

    return k;
}

/**
 * @brief Route of a request 0000 -> x, with rotation WL_ROT.
 *
 * Rotated routes: take the preimage of x, determine its route and
 * rotate every dimension along.
 *
 * @param strategy 0 = e-cube, 1 = balanced table.
 * @param x        Target node.
 * @param dims     Destination for the dimension sequence, 4 entries.
 * @return Hop count.
 */
static inline uint wl_request_dims(uint strategy, uint x, uint8_t *dims)
{
    const uint k = wl_request_dims_base(strategy,
                                        wl_rotl(x, 4u - WL_ROT), dims);
    for (uint i = 0; i < k; ++i) {
        dims[i] = (uint8_t) ((dims[i] + WL_ROT) & 3u);
    }
    return k;
}

/**
 * @brief Route of a response x -> 1111, with rotation WL_ROT.
 *
 * @param strategy 0 = e-cube, 1 = balanced table.
 * @param x        Responding node.
 * @param dims     Destination for the dimension sequence, 4 entries.
 * @return Hop count.
 */
static inline uint wl_response_dims(uint strategy, uint x, uint8_t *dims)
{
    const uint k = wl_response_dims_base(strategy,
                                         wl_rotl(x, 4u - WL_ROT), dims);
    for (uint i = 0; i < k; ++i) {
        dims[i] = (uint8_t) ((dims[i] + WL_ROT) & 3u);
    }
    return k;
}

/* ------------------------------------------------------------ */
/* Compact packets                                               */
/* ------------------------------------------------------------ */

/**
 * @brief Template of a compact packet: only the tokens.
 *
 * Unlike in the single-path benchmark, EXACTLY as many token slots
 * precede the payload as are consumed on the way. At the target the
 * payload thus always sits at bit 0.
 *
 * This is not a convenience here but a necessity: responses from
 * fourteen nodes with different hop counts arrive mixed at the sink.
 * The sink would have to know the shift BEFORE it can read the
 * marker that tells it who the packet came from -- a circle. With a
 * fixed position there is none.
 *
 * @param start Start node of the packet.
 * @param dims  Dimension sequence.
 * @param k     Number of edges.
 * @param local true: deliver locally at the target (request); false:
 *              the route ends at the sink, which consumes no token.
 * @param shift Destination: bit position where the payload belongs.
 * @return Packet word with the tokens, payload still empty.
 */
static inline uint32_t wl_template(
    uint start, const uint8_t *dims, uint k, bool local, uint *shift
) {
    uint32_t word = 0;
    uint addr = start;
    uint slot = 0;

    for (uint h = 0; h < k; ++h) {
        word |= reverse_token(token_for(addr, dims[h]))
                << (TOKEN_BITS * slot++);
        addr |= 1u << dims[h];
    }

    if (local) {
        word |= reverse_token(local_token(addr)) << (TOKEN_BITS * slot++);
    }

    *shift = TOKEN_BITS * slot;

    return word;
}

/* ------------------------------------------------------------ */
/* Randomness                                                    */
/* ------------------------------------------------------------ */

/**
 * @brief Xorshift random number.
 *
 * @param s State, gets advanced; must not be 0.
 * @return Next random number.
 */
static inline uint32_t wl_rand(uint32_t *s)
{
    uint32_t x = *s;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;

    return *s = x;
}

/**
 * @brief Uniform 0..n-1, without division.
 *
 * @param r Random number (wl_rand()).
 * @param n Upper bound, exclusive.
 * @return Value in 0..n-1.
 */
static inline uint wl_below(uint32_t r, uint n)
{
    return (uint) (((uint64_t) r * n) >> 32);
}

/*
 * Payload in the workload:
 *
 *   [ADDRESS:4][KIND:1][NUMBER:19]
 *
 *   request   ADDRESS = TARGET node, KIND = 1
 *   response  ADDRESS = responding node, KIND = 0
 *
 * The target address in the request costs nothing and makes every
 * misrouting visible: if a node receives a request with a foreign
 * address, the frame was intact, only the route was wrong. If the
 * address is nonsense, the frame itself has slipped. Before, all
 * requests carried the same 0, and both looked alike.
 */
#define WL_SEQ_MASK   0x7ffffu        /**< Mask of the running number, 19 bits */
#define WL_KIND_REQ   (1u << 19)      /**< Kind bit: 1 = request, 0 = response */

/**
 * @brief Payload of a request.
 *
 * @param target Target node.
 * @param seq    Number of the request to this target in the slot.
 * @return [ADDRESS:4][KIND=1][NUMBER:19].
 */
static inline uint32_t wl_request_payload(uint target, uint32_t seq)
{
    return ((target & 0xfu) << 20) | WL_KIND_REQ | (seq & WL_SEQ_MASK);
}

/**
 * @brief Payload of a response.
 *
 * @param node Responding node.
 * @param seq  Number of the request being answered.
 * @return [ADDRESS:4][KIND=0][NUMBER:19].
 */
static inline uint32_t wl_response_payload(uint node, uint32_t seq)
{
    return ((node & 0xfu) << 20) | (seq & WL_SEQ_MASK);
}

/**
 * @brief Name of a routing strategy for the logs.
 *
 * @param s 0 or 1.
 * @return "e-cube" or "balanced".
 */
static inline const char *wl_strategy_name(uint s)
{
    return s ? "balanced" : "e-cube";
}

#endif /* WORKLOAD_H */
