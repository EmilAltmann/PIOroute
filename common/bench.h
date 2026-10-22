#ifndef BENCH_H
#define BENCH_H

#include <stdint.h>
#include <stdbool.h>

#include "packet.h"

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
 * Wie sich 16 Boards ohne Steuerleitung einig werden
 * ------------------------------------------------------------
 *
 * Es gibt keinen Steuerkanal -- aber eine geteilte RUN-Leitung.
 * Alle fuenfzehn Knoten verlassen den Reset im selben Moment, und
 * time_us_64() zaehlt ab genau diesem Moment. Damit laeuft auf
 * jedem Board dieselbe Uhr, ohne dass ein Byte uebertragen wurde.
 *
 * Der Zeitplan ist reine Arithmetik: Aus der Uhr folgt die
 * Slotnummer, aus der Slotnummer der Pfad, und aus dem Pfad weiss
 * jeder Knoten selbst, ob er in diesem Slot Sender, Empfaenger
 * oder unbeteiligt ist. Die Quelle kennt ihren Nullpunkt, weil sie
 * die RUN-Leitung selbst losgelassen hat.
 *
 * Die Genauigkeit reicht mit grossem Abstand: Die Boards starten
 * innerhalb weniger Mikrosekunden gemeinsam, und die Quarze
 * driften mit etwa 100 ppm gegeneinander -- also 0,1 ms je
 * Sekunde. Die Ruhefenster unten sind 500 ms breit, das traegt
 * rund 40 Minuten Dauerlauf.
 *
 * ------------------------------------------------------------
 * Aufbau eines Slots
 * ------------------------------------------------------------
 *
 *   |<-- START -->|<------ Senden ------>|<---- GUARD ---->|
 *   0            100                    1600              2000 ms
 *
 * START   Alle Knoten setzen ihre State-Machines neu auf. Das ist
 *         der entscheidende Unterschied zum bisherigen Durchlauf:
 *         Ein verkeilter Knoten vergiftete dort alles, was danach
 *         gemessen wurde. Hier beginnt JEDER Slot mit einem
 *         nachweislich leeren Netz, und weil in diesem Fenster
 *         niemand sendet, ist das Neuaufsetzen gefahrlos.
 *
 * Senden  Der Sender dieses Slots speist ein, so schnell er kann.
 *         Das ist das Messfenster.
 *
 * GUARD   Der Sender schweigt, das Netz laeuft leer. Ohne dieses
 *         Fenster wuerden Nachzuegler dem naechsten Slot
 *         zugeschlagen.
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

/* ------------------------------------------------------------ */
/* Zeitplan                                                      */
/* ------------------------------------------------------------ */

#ifndef BENCH_SLOT_MS
#define BENCH_SLOT_MS   2000u
#endif

#ifndef BENCH_START_MS
#define BENCH_START_MS   100u
#endif

#ifndef BENCH_GUARD_MS
#define BENCH_GUARD_MS   400u
#endif

/*
 * Vorlauf nach dem Reset, bevor Slot 0 beginnt.
 *
 * Nicht die Boards brauchen das -- die sind nach 1,5 s bereit --,
 * sondern der HOST: Fuenfzehn CDC-Geraete melden sich neu an, und
 * bis die Aufzeichnung wieder an allen haengt, vergehen Sekunden.
 * Zu kurz gewaehlt, fehlen reproduzierbar immer dieselben ersten
 * Slots.
 */
#ifndef BENCH_EPOCH_MS
#define BENCH_EPOCH_MS  8000u
#endif

#define BENCH_SEND_MS \
    (BENCH_SLOT_MS - BENCH_START_MS - BENCH_GUARD_MS)

/* Anzahl Pfade; bench_count() prueft das beim Start nach. */
#define BENCH_PATHS 152u

#define BENCH_SINK_ADDRESS 0xFu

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
 * Welcher Token-Index fuehrt von addr in Dimension dim?
 *
 * Ausgaenge sind die noch nicht gesetzten Bits, aufsteigend
 * gezaehlt -- dieselbe Regel wie in der Sprungtabelle des Routers.
 */
static inline uint bench_token_for(uint addr, uint dim)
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

    return CUBE_DIMENSIONS;     /* unerreichbar */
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
                p->token[h] = (uint8_t) bench_token_for(addr, p->dim[h]);
                addr |= 1u << p->dim[h];
                p->node[h + 1u] = (uint8_t) addr;
            }

            p->target = (uint8_t) addr;

            /*
             * Die Senke hat keinen Router -- sie verbraucht kein
             * Token. Jedes andere Ziel braucht eines, das auf
             * LOCAL zeigt.
             */
            if (addr == BENCH_SINK_ADDRESS) {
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
/* Uhr                                                           */
/* ------------------------------------------------------------ */

typedef struct {
    int32_t  global;        /* fortlaufende Slotnummer, -1 = Vorlauf */
    uint16_t slot;          /* global % BENCH_PATHS */
    uint16_t pass;          /* global / BENCH_PATHS */
    uint32_t in_slot_ms;
} bench_time_t;

static inline void bench_now(uint64_t t_us, bench_time_t *out)
{
    const uint64_t ms = t_us / 1000u;

    if (ms < BENCH_EPOCH_MS) {
        out->global = -1;
        out->slot = 0;
        out->pass = 0;
        out->in_slot_ms = (uint32_t) ms;
        return;
    }

    const uint64_t e = ms - BENCH_EPOCH_MS;
    const uint64_t g = e / BENCH_SLOT_MS;

    out->global = (int32_t) g;
    out->slot = (uint16_t) (g % BENCH_PATHS);
    out->pass = (uint16_t) (g / BENCH_PATHS);
    out->in_slot_ms = (uint32_t) (e % BENCH_SLOT_MS);
}

/* Darf in diesem Augenblick gesendet werden? */
static inline bool bench_sending(const bench_time_t *t)
{
    return t->global >= 0 &&
           t->in_slot_ms >= BENCH_START_MS &&
           t->in_slot_ms <  BENCH_START_MS + BENCH_SEND_MS;
}

/* ------------------------------------------------------------ */
/* Ausgabe                                                       */
/* ------------------------------------------------------------ */

static inline void bench_addr_str(uint addr, char *buf)
{
    for (int b = CUBE_DIMENSIONS - 1; b >= 0; --b) {
        *buf++ = ((addr >> b) & 1u) ? '1' : '0';
    }
    *buf = '\0';
}

/* Braucht mindestens 5*(4+1) Zeichen. */
static inline void bench_path_str(const bench_path_t *p, char *buf)
{
    for (uint h = 0; h <= p->hops; ++h) {
        if (h) {
            *buf++ = '>';
        }
        bench_addr_str(p->node[h], buf);
        buf += CUBE_DIMENSIONS;
    }
    *buf = '\0';
}

/* ------------------------------------------------------------ */
/* Slotgrenzen als absolute Zeitpunkte                           */
/* ------------------------------------------------------------ */

/*
 * bench_now() teilt durch 64 Bit, und der Cortex-M0+ hat keinen
 * Dividierer -- in der Sendeschleife waeren das mehrere hundert
 * Takte je Paket. Die Grenzen werden deshalb einmal je Slot
 * ausgerechnet; in der Schleife steht dann nur noch ein Vergleich.
 *
 * t0 ist der Nullpunkt der KNOTENUHR. Auf den Knoten ist er 0
 * (time_us_64() zaehlt ab dem Reset); die Quelle setzt ihn auf den
 * Augenblick, in dem sie die RUN-Leitung losliess.
 */
static inline uint64_t bench_slot_end_us(uint64_t t0, int32_t global)
{
    const uint64_t epoch = t0 + (uint64_t) BENCH_EPOCH_MS * 1000u;

    if (global < 0) {
        return epoch;
    }

    return epoch + ((uint64_t) global + 1u) *
                   ((uint64_t) BENCH_SLOT_MS * 1000u);
}

static inline uint64_t bench_send_start_us(uint64_t slot_end)
{
    return slot_end -
           (uint64_t) (BENCH_SEND_MS + BENCH_GUARD_MS) * 1000u;
}

static inline uint64_t bench_send_end_us(uint64_t slot_end)
{
    return slot_end - (uint64_t) BENCH_GUARD_MS * 1000u;
}

/*
 * Bitumkehr in konstanter Zeit.
 *
 * Der Router baut seinen ISR per Shift-LEFT auf, das erste
 * empfangene Bit liegt also oben. Die Schleifenvariante kostet
 * rund 130 Takte -- bei 55000 Paketen je Sekunde ist der
 * Empfaenger damit spuerbar mit Rechnen statt mit Empfangen
 * beschaeftigt, und genau das wuerde die Messung verfaelschen.
 */
static inline uint32_t bench_reverse32(uint32_t v)
{
    v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
    v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
    v = ((v >> 4) & 0x0f0f0f0fu) | ((v & 0x0f0f0f0fu) << 4);
    v = ((v >> 8) & 0x00ff00ffu) | ((v & 0x00ff00ffu) << 8);

    return (v >> 16) | (v << 16);
}

#endif /* BENCH_H */
