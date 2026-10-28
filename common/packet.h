#ifndef PACKET_H
#define PACKET_H

/**
 * @file packet.h
 * @brief Packet geometry, routing tokens and link pin assignment.
 *
 * Packet geometry of the directed 4D hypercube.
 *
 * EVERY link carries exactly 32 bits -- regardless of hop depth.
 * This is not a convenience but a hard requirement of the input
 * stage: it buffers a whole packet in the ISR and then shifts it
 * back out. That only works without alignment trouble if exactly
 * 32 bits go in -- with shorter packets the padding ends up at the
 * front instead of the back, and the next node would read zeros as
 * its routing token.
 *
 *   [T:2][REST:30]
 *
 * Every node consumes its 2-bit token and appends two zeros at the
 * back, so 32 bits go out again. After four hops all eight route
 * bits are used up:
 *
 *   [T0:2][T1:2][T2:2][T3:2][PAYLOAD:24]
 *
 * ------------------------------------------------------------
 * Why the token is node-relative
 * ------------------------------------------------------------
 *
 * Two bits are not enough for four dimensions PLUS local delivery.
 * They are enough for the targets a single node actually has: a
 * transit node with k inputs has 4-k outputs, so at most three,
 * plus LOCAL -- that makes four.
 *
 * The token therefore indexes the target list of THIS node: the
 * dimensions in which its address bit is 0, in ascending order,
 * followed by LOCAL.
 *
 *   Node 0001 (outputs D1,D2,D3):  0=D1 1=D2 2=D3 3=LOCAL
 *   Node 0011 (outputs D2,D3):     0=D2 1=D3 2=LOCAL
 *   Node 0111 (output D3):         0=D3 1=LOCAL
 *   Node 0000 (source, all four):  0=D0 1=D1 2=D2 3=D3
 *
 * The source knows the topology and builds the route accordingly.
 * The price is that route generation has to know the node
 * addresses along the path -- which it does anyway.
 *
 * The gain: the jump table in the router shrinks from eight to four
 * entries. Without these four instructions the node with three
 * outputs does not fit into one PIO block.
 */

#define SOURCE_ADDRESS      0x0u      /**< Address of the source */
#define SINK_ADDRESS        0xFu      /**< Address of the sink */

#define PACKET_TOTAL_BITS   32        /**< Bits per packet on every link */
#define TOKEN_BITS          2         /**< Bits per routing token */
#define CUBE_DIMENSIONS     4         /**< Dimensions of the cube */

/** All links carry the full packet length. */
#define LINK_BITS           PACKET_TOTAL_BITS

/** What is left after all four hops. */
#define PAYLOAD_BITS \
    (PACKET_TOTAL_BITS - TOKEN_BITS * CUBE_DIMENSIONS)

/**
 * What the input stage puts on the internal link: the packet plus
 * the padding bits the router appends at the back again.
 */
#define RELAY_BITS (LINK_BITS + TOKEN_BITS)

/**
 * @brief Swaps the two bits of a routing token.
 *
 * The token travels MSB-first over the wire, because the receiver
 * builds it up by shifting left and so it lands in the low bits --
 * where OUT PC takes it directly as the jump table index. Everything
 * else travels LSB-first, so the token has to be reversed when it is
 * generated.
 *
 * @param token Token index 0..3.
 * @return The token with its bits swapped, as it belongs in the packet word.
 */
static inline uint32_t reverse_token(uint32_t token)
{
    return
        ((token & 0x1u) << 1) |
        ((token & 0x2u) >> 1);
}

/**
 * Target list of a node: index -> dimension, or LOCAL_TARGET.
 * Follows from the address alone.
 */
#define LOCAL_TARGET 0xFFu

/**
 * @brief Target of a token at a node.
 *
 * The target list follows from the address alone: the dimensions in
 * which the address bit is 0, in ascending order, followed by LOCAL.
 *
 * @param address Address of the node.
 * @param token   Token index 0..3.
 * @return Dimension of the output, or ::LOCAL_TARGET for local
 *         delivery (the first index past the outputs).
 */
static inline uint target_dimension(uint address, uint token)
{
    uint index = 0;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        if (((address >> d) & 1u) == 0u) {
            if (index == token) {
                return d;
            }
            index++;
        }
    }

    return LOCAL_TARGET;    /* first index past the outputs */
}

/**
 * @brief Which token index leads from a node into a dimension?
 *
 * Outputs are the bits not yet set, counted in ascending order --
 * the same rule as in the router's jump table.
 *
 * @param addr Address of the node in front of the edge.
 * @param dim  Dimension of the edge; the address bit must be 0.
 * @return Token index 0..2, or ::CUBE_DIMENSIONS if dim is not an
 *         output of this node.
 */
static inline uint token_for(uint addr, uint dim)
{
    uint index = 0;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        if (addr & (1u << d)) {
            continue;
        }
        if (d == dim) {
            return index;
        }
        index++;
    }

    return CUBE_DIMENSIONS;     /* unreachable */
}

/**
 * @brief Token that leads to local delivery at a node.
 *
 * @param address Address of the node.
 * @return Number of its outputs -- LOCAL follows directly after them.
 */
static inline uint local_token(uint address)
{
    uint outputs = 0;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        if (((address >> d) & 1u) == 0u) {
            outputs++;
        }
    }

    return outputs;
}

/**
 * @brief Bit reversal of a 32-bit word in constant time.
 *
 * The router builds its ISR by shifting LEFT, so the first bit
 * received ends up on top. The loop variant costs around 130
 * cycles -- at 55000 packets per second the receiver would then be
 * noticeably busy computing instead of receiving, and that is
 * exactly what would distort the measurement.
 *
 * @param v Word.
 * @return v with its bit order reversed.
 */
static inline uint32_t reverse32(uint32_t v)
{
    v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
    v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
    v = ((v >> 4) & 0x0f0f0f0fu) | ((v & 0x0f0f0f0fu) << 4);
    v = ((v >> 8) & 0x00ff00ffu) | ((v & 0x00ff00ffu) << 8);

    return (v >> 16) | (v << 16);
}

/**
 * @brief Address as four digits, e.g. "0110".
 *
 * @param addr Address 0..15.
 * @param buf  Destination, at least 5 characters.
 */
static inline void addr_str(uint addr, char *buf)
{
    for (int b = CUBE_DIMENSIONS - 1; b >= 0; --b) {
        *buf++ = ((addr >> b) & 1u) ? '1' : '0';
    }
    *buf = '\0';
}

/*
 * Pin assignment of a link. Every directed connection occupies four
 * consecutive GPIOs; dimension d sits at LINK_PIN_BASE + 4 * d.
 *
 *   +0  DATA     from the sender
 *   +1  STROBE   from the sender
 *   +2  SELECT   from the sender, frames the packet
 *   +3  READY    from the receiver
 *
 * On the receiving side all four pins are used. On the sending side
 * of a transit node the outputs share DATA and STROBE (otherwise the
 * bit loop would not fit into the router); there only SELECT and
 * READY are dimension specific.
 */
#define LINK_PIN_BASE   2             /**< GPIO of the first pin of dimension 0 */
#define LINK_PIN_STRIDE 4             /**< Pins per link */

/**
 * @brief GPIO numbers of a link in dimension d.
 *
 * LINK_DATA, LINK_STROBE, LINK_SELECT and LINK_READY give the four
 * consecutive pins of the canonical block (see above).
 */
#define LINK_DATA(d)   (LINK_PIN_BASE + LINK_PIN_STRIDE * (d))
#define LINK_STROBE(d) (LINK_DATA(d) + 1)  /**< STROBE pin of the link in dimension d */
#define LINK_SELECT(d) (LINK_DATA(d) + 2)  /**< SELECT pin of the link in dimension d */
#define LINK_READY(d)  (LINK_DATA(d) + 3)  /**< READY pin of the link in dimension d */

#endif /* PACKET_H */
