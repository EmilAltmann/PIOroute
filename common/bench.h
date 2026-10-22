#ifndef BENCH_H
#define BENCH_H

#include <stdint.h>
#include <stdbool.h>

#include "packet.h"
#include "slot.h"

/*
 * ============================================================
 * Einzelpfad-Benchmark des gerichteten 4D-Hypercubes
 * ============================================================
 *
 * Gemessen wird JEDER gerichtete Pfad des Wuerfels einzeln, ohne
 * Ueberlagerung durch andere Stroeme. Ein Pfad ist ein Startknoten
 * plus eine REIHENFOLGE von Dimensionen -- denn 0001 -> 0011 ->
 * 0111 und 0001 -> 0101 -> 0111 verbinden dieselben Knoten ueber
 * verschiedene Kanten und sind deshalb verschiedene Messobjekte.
 *
 *   Startknoten  freie Dimensionen m   Pfade (geordnete Tupel)
 *   0000         4                     4 + 12 + 24 + 24  =  64
 *   je 1 Bit     3                     3 +  6 +  6       =  15   (x4)
 *   je 2 Bit     2                     2 +  2            =   4   (x6)
 *   je 3 Bit     1                     1                 =   1   (x4)
 *   1111         0                                           0
 *                                                        ------
 *                                                          152
 *
 * Darin enthalten sind die 24 Wege Quelle -> Senke und alle
 * Knoten-zu-Knoten-Strecken. Jede der 32 Kanten kommt vor.
 *
 * ------------------------------------------------------------
 * Was im Paket steht
 * ------------------------------------------------------------
 *
 *   [T0:2][T1:2][T2:2][T3:2][KENNUNG:4][ZAEHLER:20]
 *
 * IMMER vier Tokenslots, unabhaengig von der Pfadlaenge. Dadurch
 * liegt die Nutzlast bei eingespeisten und Quellpaketen an
 * derselben Stelle, und der Empfaenger rechnet die Verschiebung
 * aus dem Pfad aus, statt sie aus einem Uebersetzungsschalter zu
 * beziehen.
 *
 * KENNUNG ist die ADRESSE DES SENDERS. Damit sagt jedes Paket, wo
 * es herkam -- ein Knoten, der fremden Verkehr abgreift, faellt
 * sofort auf, statt wie bisher ueber Indizienketten gesucht werden
 * zu muessen.
 *
 * ZAEHLER beginnt in jedem Slot bei null. Der Empfaenger bekommt
 * damit drei Groessen geschenkt:
 *
 *   empfangen   = Anzahl gezaehlter Pakete
 *   gesendet    = groesster gesehener Zaehler + 1
 *   verlust     = Differenz
 *
 * Ein blosser Paketzaehler koennte Verluste nicht von einem
 * langsamen Sender unterscheiden.
 */

/* Anzahl Pfade; bench_count() prueft das beim Start nach. */
#define BENCH_PATHS 152u


/* ------------------------------------------------------------ */
/* Ein Pfad                                                      */
/* ------------------------------------------------------------ */

typedef struct {
    uint8_t start;          /* Startknoten */
    uint8_t target;         /* Zielknoten */
    uint8_t hops;           /* Anzahl Kanten, 1..4 */
    uint8_t dim[4];         /* Dimensionsfolge */
    uint8_t node[5];        /* node[0]=start ... node[hops]=target */
    uint8_t token[4];       /* Routing-Token, Slot 0..3 */
    uint8_t tokens_used;    /* wie viele Slots belegt sind */
} bench_path_t;

/* Freie Dimensionen einer Adresse, aufsteigend. */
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

/* Anzahl geordneter k-Tupel aus m Elementen. */
static inline uint bench_perm_count(uint m, uint k)
{
    uint n = 1;

    for (uint i = 0; i < k; ++i) {
        n *= (m - i);
    }

    return n;
}

/*
 * Das rang-te geordnete k-Tupel aus pool[0..m-1].
 *
 * Gemischtes Stellenwertsystem: die erste Stelle waehlt aus m
 * Elementen, die zweite aus den verbliebenen m-1 und so fort.
 * Gewaehltes wird aus der Arbeitsliste entfernt, damit keine
 * Dimension zweimal vorkommt.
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

/*
 * Pfad Nummer index. Reihenfolge: Startknoten aufsteigend, darin
 * Pfadlaenge aufsteigend, darin die Tupel in Rangfolge.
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
             * Knotenfolge und Token in einem Durchgang. Token sind
             * knotenrelativ, haengen also am Knoten VOR der Kante.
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
             * Die Senke hat keinen Router -- sie verbraucht kein
             * Token. Jedes andere Ziel braucht eines, das auf
             * LOCAL zeigt.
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

/* Nur zur Selbstpruefung beim Start. */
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

/*
 * Wie viele UNVERBRAUCHTE Tokenslots stehen der Nutzlast beim
 * Empfaenger noch voran?
 *
 * Jeder Knoten verbraucht zwei Bit und haengt hinten zwei Nullen
 * an; die Nutzlast rueckt also je Hop um einen Slot nach vorn.
 * Gebaut wird immer mit vier Slots.
 */
static inline uint bench_lead_slots(const bench_path_t *p)
{
    return CUBE_DIMENSIONS - p->tokens_used;
}

/* Bitposition der Nutzlast beim Empfaenger. */
static inline uint bench_payload_shift(const bench_path_t *p)
{
    return TOKEN_BITS * bench_lead_slots(p);
}

/*
 * Paket bauen: vier Tokenslots, dann die Nutzlast.
 *
 * Gilt fuer Quelle wie Einspeiser. Die Quelle verbraucht Token 0
 * in Software und schiebt das Wort um TOKEN_BITS nach rechts; der
 * Einspeiser legt das Wort unveraendert auf den internen Link, wo
 * sein eigener Router Token 0 verbraucht. Beides fuehrt auf
 * dasselbe Bitmuster hinter dem ersten Knoten.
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

/* Nutzlast: Kennung = Senderadresse, dann der Slotzaehler. */
static inline uint32_t bench_payload(uint sender, uint32_t seq)
{
    return ((sender & 0xfu) << 20) | (seq & 0x0fffffu);
}

/* ------------------------------------------------------------ */
/* Ausgabe                                                       */
/* ------------------------------------------------------------ */

/* Braucht mindestens 5*(4+1) Zeichen. */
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
