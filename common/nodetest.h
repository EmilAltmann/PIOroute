#ifndef NODETEST_H
#define NODETEST_H

#include <stdint.h>
#include <stdbool.h>

#include "packet.h"
#include "bench.h"
#include "workload.h"   /* wl_template, wl_popcount */

/*
 * ============================================================
 * Knotentest: einen einzelnen Knoten unter Volllast pruefen
 * ============================================================
 *
 * Ein Pruefling X. Jeder seiner Eingaenge bekommt von der Quelle
 * einen eigenen Zubringerstrom, alle gleichzeitig und so schnell
 * es geht. X stellt einen einstellbaren Anteil lokal zu, reicht
 * den Rest reihum ueber ALLE seine Ausgaenge zur Senke weiter und
 * speist auf Wunsch selbst ein.
 *
 * ------------------------------------------------------------
 * Warum nur X belastet wird
 * ------------------------------------------------------------
 *
 * Die Zubringerwege sind knotendisjunkt und beginnen auf
 * verschiedenen Ausgaengen der Quelle -- die klassische zyklische
 * Konstruktion im Hyperwuerfel: Hat X die Bits b0 < b1 < b2, laeuft
 * der Strom fuer Eingang b0 ueber b1, b2 und dann b0 hinein, der
 * fuer b1 ueber b2, b0, b1 und so fort. Jeder Knoten unterwegs
 * traegt damit genau EINEN Strom und ist weit unter seiner Grenze.
 * Dasselbe gilt fuer die Wege von X zur Senke, ueber die
 * Null-Bits. Zubringer (Teilmengen von X) und Abfluesse
 * (Obermengen) koennen sich nicht beruehren.
 *
 * Was schiefgeht, geht also bei X schief -- oder an einer der
 * Kanten, die direkt an X haengen.
 *
 * ------------------------------------------------------------
 * Slotplan
 * ------------------------------------------------------------
 *
 * Je Pruefling:   Eingaenge   jeder einzeln, dann alle zusammen
 *               x Lokalanteil 0 %, 50 %, 100 %
 *               x Einspeisen  aus, an
 *
 * Der Vergleich "einzeln gegen alle zusammen" ist der Kern: Ein
 * Eingang allein war im Einzelpfad-Benchmark immer sauber, der
 * Lastbetrieb kippte erst bei Gleichzeitigkeit.
 *
 * NT_DUT waehlt den Pruefling (Adresse 1..14); 0 prueft alle
 * vierzehn Transitknoten nacheinander.
 *
 * ------------------------------------------------------------
 * Nutzlast
 * ------------------------------------------------------------
 *
 *   [ART:2][EINGANG:2][AUSGANG:2][NUMMER:18]
 *
 *   ART 0  lokal bei X zugestellt     (EINGANG gilt)
 *   ART 1  durch X zur Senke          (EINGANG und AUSGANG gelten)
 *   ART 2  von X eingespeist          (AUSGANG gilt)
 *
 * EINGANG und AUSGANG sind Dimensionen. Jeder Strom hat seine eigene
 * fortlaufende Nummer; 18 Bit reichen fuer 262 000 Pakete je Slot
 * und Strom, mehr als ein Link in 1,5 s traegt.
 */

#ifndef NT_DUT
#define NT_DUT 0u
#endif

#define NT_KIND_LOCAL   0u
#define NT_KIND_FORWARD 1u
#define NT_KIND_INJECT  2u

#define NT_SEQ_MASK 0x3ffffu
#define NT_STREAMS  64u

static const uint8_t nt_local_pct[3] = { 0u, 50u, 100u };

typedef struct {
    uint8_t dut;        /* Pruefling */
    uint8_t inmask;     /* aktive Eingaenge, als Dimensionsbits */
    uint8_t local_pct;  /* Anteil lokal zugestellter Zubringerpakete */
    uint8_t inject;     /* speist X selbst ein? */
} nt_cfg_t;

static inline uint nt_stream(uint kind, uint in, uint out)
{
    return (kind << 4) | ((in & 3u) << 2) | (out & 3u);
}

static inline uint32_t nt_payload(uint stream, uint32_t seq)
{
    return ((stream & 63u) << 18) | (seq & NT_SEQ_MASK);
}

/* Bits einer Adresse aufsteigend; liefert die Anzahl. */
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

/* Wie viele Eingangsmasken ein Knoten bekommt: jede einzeln, plus alle. */
static inline uint nt_mask_count(uint x)
{
    const uint k = wl_popcount(x);
    return k > 1u ? k + 1u : k;
}

static inline uint nt_cfg_count(uint x)
{
    return nt_mask_count(x) * 3u * 2u;
}

static inline uint nt_first_dut(void) { return NT_DUT ? NT_DUT : 1u; }
static inline uint nt_last_dut(void)  { return NT_DUT ? NT_DUT : 14u; }

static inline uint nt_slots(void)
{
    uint n = 0;

    for (uint x = nt_first_dut(); x <= nt_last_dut(); ++x) {
        n += nt_cfg_count(x);
    }

    return n;
}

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
        const uint m = slot / 6u;            /* Maskenindex */
        const uint r = slot % 6u;

        c->dut       = (uint8_t) x;
        c->inmask    = (uint8_t) (m < k ? (1u << in[m]) : x);
        c->local_pct = nt_local_pct[r / 2u];
        c->inject    = (uint8_t) (r % 2u);
        return;
    }

    c->dut = 0; c->inmask = 0; c->local_pct = 0; c->inject = 0;
}

/*
 * Zubringer fuer Eingang d von X: Dimensionsfolge 0000 -> X, deren
 * LETZTE Kante d ist. Liefert die Hop-Zahl (popcount(X)).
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

/*
 * Abfluss ueber Ausgang o von X: Dimensionsfolge X -> 1111, deren
 * ERSTE Kante o ist. Liefert die Hop-Zahl (4 - popcount(X)).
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

/* Ueber welchen Senkeneingang der Abfluss ueber o ankommt. */
static inline uint nt_sink_dim(uint x, uint o)
{
    uint8_t dims[CUBE_DIMENSIONS];
    const uint m = nt_egress_dims(x, o, dims);
    return dims[m - 1u];
}

static inline void nt_now(uint64_t t_us, uint total, bench_time_t *out)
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
    out->slot = (uint16_t) (g % total);
    out->pass = (uint16_t) (g / total);
    out->in_slot_ms = (uint32_t) (e % BENCH_SLOT_MS);
}

#endif /* NODETEST_H */
