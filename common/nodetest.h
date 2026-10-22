#ifndef NODETEST_H
#define NODETEST_H

#include <stdint.h>
#include <stdbool.h>

#include "packet.h"
#include "workload.h"   /* wl_template, wl_popcount */

/**
 * @file nodetest.h
 * @brief Knotentest: Konfigurationen, Zubringer- und Abflusswege, Nutzlast.
 *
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
#define NT_DUT 0u                     /**< Pruefling (Adresse 1..14), 0 = alle nacheinander (setzt CMake) */
#endif

#define NT_KIND_LOCAL   0u            /**< Strom: lokal beim Pruefling zugestellt */
#define NT_KIND_FORWARD 1u            /**< Strom: durch den Pruefling zur Senke */
#define NT_KIND_INJECT  2u            /**< Strom: vom Pruefling eingespeist */

#define NT_SEQ_MASK 0x3ffffu          /**< Maske der laufenden Nummer, 18 Bit */
#define NT_STREAMS  64u               /**< Anzahl moeglicher Stroeme (6 Bit) */

static const uint8_t nt_local_pct[3] = { 0u, 50u, 100u };  /**< Lokalanteile der Slots in Prozent */

/**
 * @brief Konfiguration eines Knotentest-Slots.
 */
typedef struct {
    uint8_t dut;        /**< Pruefling */
    uint8_t inmask;     /**< aktive Eingaenge, als Dimensionsbits */
    uint8_t local_pct;  /**< Anteil lokal zugestellter Zubringerpakete */
    uint8_t inject;     /**< speist X selbst ein? */
} nt_cfg_t;

/**
 * @brief Nummer eines Stroms.
 *
 * @param kind NT_KIND_LOCAL, NT_KIND_FORWARD oder NT_KIND_INJECT.
 * @param in   Eingangsdimension beim Pruefling (lokal, weiter).
 * @param out  Ausgangsdimension beim Pruefling (weiter, eingespeist).
 * @return Strom 0 .. NT_STREAMS - 1 = [ART:2][EINGANG:2][AUSGANG:2].
 */
static inline uint nt_stream(uint kind, uint in, uint out)
{
    return (kind << 4) | ((in & 3u) << 2) | (out & 3u);
}

/**
 * @brief Nutzlast eines Knotentest-Pakets.
 *
 * @param stream Strom (nt_stream()).
 * @param seq    Laufende Nummer im Strom, 18 Bit.
 * @return [STROM:6][NUMMER:18].
 */
static inline uint32_t nt_payload(uint stream, uint32_t seq)
{
    return ((stream & 63u) << 18) | (seq & NT_SEQ_MASK);
}

/**
 * @brief Gesetzte oder freie Bits einer Adresse, aufsteigend.
 *
 * @param x   Adresse.
 * @param set true: gesetzte Bits (Eingaenge), false: freie (Ausgaenge).
 * @param out Ziel, ::CUBE_DIMENSIONS Eintraege.
 * @return Anzahl.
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
 * @brief Wie viele Eingangsmasken ein Knoten bekommt.
 *
 * @param x Pruefling.
 * @return Jeder Eingang einzeln, dazu alle zusammen (bei mehr als einem).
 */
static inline uint nt_mask_count(uint x)
{
    const uint k = wl_popcount(x);
    return k > 1u ? k + 1u : k;
}

/**
 * @brief Anzahl der Slots eines Pruefling.
 *
 * @param x Pruefling.
 * @return Eingangsmasken x 3 Lokalanteile x 2 (Einspeisen aus/an).
 */
static inline uint nt_cfg_count(uint x)
{
    return nt_mask_count(x) * 3u * 2u;
}

/**
 * @brief Erster Pruefling des Durchlaufs.
 *
 * @return NT_DUT, oder 1 wenn alle vierzehn geprueft werden.
 */
static inline uint nt_first_dut(void) { return NT_DUT ? NT_DUT : 1u; }
/**
 * @brief Letzter Pruefling des Durchlaufs.
 *
 * @return NT_DUT, oder 14 wenn alle vierzehn geprueft werden.
 */
static inline uint nt_last_dut(void)  { return NT_DUT ? NT_DUT : 14u; }

/**
 * @brief Slots je Durchlauf.
 *
 * @return Summe von nt_cfg_count() ueber alle Pruefling.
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
 * @brief Konfiguration eines Slots.
 *
 * @param slot Slot im Durchlauf.
 * @param c    Ziel; liegt slot ausserhalb, ist alles 0.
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

/**
 * @brief Zubringerweg fuer Eingang d von X.
 *
 * Dimensionsfolge 0000 -> X, deren LETZTE Kante d ist.
 *
 * @param x    Pruefling.
 * @param d    Eingangsdimension von x.
 * @param dims Ziel, 4 Eintraege.
 * @return Hop-Zahl, popcount(x).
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
 * @brief Abflussweg ueber Ausgang o von X.
 *
 * Dimensionsfolge X -> 1111, deren ERSTE Kante o ist.
 *
 * @param x    Pruefling.
 * @param o    Ausgangsdimension von x.
 * @param dims Ziel, 4 Eintraege.
 * @return Hop-Zahl, 4 - popcount(x).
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
 * @brief Ueber welchen Senkeneingang der Abfluss ueber o ankommt.
 *
 * @param x Pruefling.
 * @param o Ausgangsdimension von x.
 * @return Dimension der letzten Kante.
 */
static inline uint nt_sink_dim(uint x, uint o)
{
    uint8_t dims[CUBE_DIMENSIONS];
    const uint m = nt_egress_dims(x, o, dims);
    return dims[m - 1u];
}

#endif /* NODETEST_H */
