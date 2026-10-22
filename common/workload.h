#ifndef WORKLOAD_H
#define WORKLOAD_H

#include <stdint.h>
#include <stdbool.h>

#include "packet.h"

/**
 * @file workload.h
 * @brief Lastbetrieb: Laststufen, Routing-Strategien, kompakte Pakete.
 *
 * ============================================================
 * Lastbetrieb: Anfrage -> Antwort
 * ============================================================
 *
 * Ein verteiltes System im Kleinen. Die Quelle ist der Client: Sie
 * schickt Anfragen an zufaellig gewaehlte Transitknoten. Jeder
 * Knoten, der eine Anfrage bekommt, antwortet nach einer
 * zufaelligen Bearbeitungszeit an die Senke -- dem Sammler, wie
 * bei Scatter/Gather oder MapReduce.
 *
 * Damit passiert endlich, wofuer die Einspeisung gebaut wurde:
 * Fuenfzehn Knoten senden GLEICHZEITIG. Antworten konkurrieren an
 * jedem Knoten mit durchlaufenden Anfragen und mit den Antworten
 * anderer Knoten um den internen Link -- echte Arbitrierung unter
 * Last statt eines einzelnen Stroms.
 *
 * Eine Eigenschaft des gerichteten Wuerfels macht die Rechnung
 * angenehm: Anfrage (0000 -> X, popcount(X) Hops) und Antwort
 * (X -> 1111, 4 - popcount(X) Hops) ergeben zusammen IMMER genau
 * vier Kanten. Jede Transaktion kostet das Netz gleich viel, egal
 * welchen Knoten sie trifft.
 *
 * ------------------------------------------------------------
 * Was gemessen wird
 * ------------------------------------------------------------
 *
 * Jeder Slot faehrt eine feste Angebotslast (Anfragen je Sekunde,
 * Poisson-verteilt) mit einer von zwei Routingstrategien. Ueber
 * alle Slots entsteht die klassische Kurve: getragene ueber
 * angebotener Last, und wo sie abknickt, sitzt der Engpass.
 *
 * Dreifache Buchfuehrung je Knoten und Slot:
 *
 *   Quelle   wie viele Anfragen an X gingen
 *   X        wie viele ankamen, wie viele beantwortet wurden
 *   Senke    wie viele Antworten von X ankamen
 *
 * Die Antwort traegt die Sequenznummer der Anfrage zurueck. Eine
 * lueckenlose Folge an der Senke beweist damit den GANZEN
 * Rundweg, nicht nur die letzte Strecke.
 *
 * Gemessen wird ausserdem, wie lange eine faellige Antwort am
 * Knoten auf den Einspeiser warten musste. Das ist der Rueckstau
 * des Netzes, gesehen von dort, wo er entsteht -- und anders als
 * eine Ende-zu-Ende-Latenz braucht er keine Uhr eines anderen
 * Boards.
 */

/* ------------------------------------------------------------ */
/* Slotplan                                                      */
/* ------------------------------------------------------------ */

/* Angebotene Last in Anfragen je Sekunde; 0 = so schnell es geht. */
#define WL_LEVELS 12u                 /**< Anzahl der Laststufen */

/** Angebotene Last je Stufe in Anfragen/s; 0 = so schnell es geht */
static const uint32_t wl_rate[WL_LEVELS] = {
     10000u,  20000u,  40000u,  60000u,  80000u, 100000u,
    120000u, 140000u, 160000u, 200000u, 250000u,       0u
};

/**
 * Routingstrategien.
 *
 *   0  e-cube (Dimension-Order): Bits aufsteigend setzen. Der
 *      Lehrbuchstandard, ohne Tabelle, ohne Absprache.
 *
 *   1  ausgeglichen: eine statische Tabelle, die die erwartete
 *      Last auf Kanten und Router verteilt (das Modell in
 *      tools/last_auswertung.py rechnet sie nach). Bei e-cube tragen 0000->0001 und 0111
 *      die Haelfte allen Verkehrs; hier verteilt er sich.
 */
#define WL_STRATEGIES 2u

#define WL_SLOTS (WL_LEVELS * WL_STRATEGIES)  /**< Slots je Durchlauf */

/*
 * Stufen und Strategien verschraenkt, nicht hintereinander: Liefe
 * erst e-cube komplett und dann die Tabelle, steckte jede Drift
 * ueber die Laufzeit unbemerkt im Vergleich.
 */
/*
 * Eingrenzung (Fehlersuche):
 *
 *   WL_TARGET_MASK  welche Knoten Anfragen bekommen, als Bitmaske
 *                   ueber die Adresse. 0x7FFE = alle vierzehn.
 *   WL_ECUBE_ONLY   beide Slots einer Stufe fahren e-cube.
 *
 * Mit e-cube und Zielen nur in der unteren Haelfte (0x00FE) laeuft
 * ueber die obere Haelfte logisch NICHTS: Anfragen bleiben in
 * Teilmengen ihres Ziels, und Antworten setzen Bit 3 erst auf der
 * letzten Kante 0111 -> 1111. Ein Knoten wie 1110 hat dann keinen
 * einzigen Grund, etwas zu empfangen.
 */
#ifndef WL_TARGET_MASK
#define WL_TARGET_MASK 0x7FFEu        /**< Ziele der Anfragen als Bitmaske (setzt CMake) */
#endif
#ifndef WL_ECUBE_ONLY
#define WL_ECUBE_ONLY 0               /**< 1: alle Slots e-cube (setzt CMake) */
#endif
/* Gegenstueck: beide Slots einer Stufe fahren die ausgeglichene Tabelle. */
#ifndef WL_BALANCED_ONLY
#define WL_BALANCED_ONLY 0            /**< 1: alle Slots ausgeglichen (setzt CMake) */
#endif

/**
 * @brief Laststufe eines Slots.
 *
 * @param slot Slot im Durchlauf.
 * @return Index in wl_rate[].
 */
static inline uint wl_level(uint slot)    { return slot / WL_STRATEGIES; }
/**
 * @brief Routing-Strategie eines Slots.
 *
 * Stufen und Strategien wechseln sich ab; WL_ECUBE_ONLY bzw.
 * WL_BALANCED_ONLY halten sie fest.
 *
 * @param slot Slot im Durchlauf.
 * @return 0 = e-cube, 1 = ausgeglichene Tabelle.
 */
static inline uint wl_strategy(uint slot)
{
    if (WL_ECUBE_ONLY)    return 0u;
    if (WL_BALANCED_ONLY) return 1u;
    return slot % WL_STRATEGIES;
}

/*
 * Bearbeitungszeit eines Knotens: gleichverteilt 0..WL_DELAY_MAX_US.
 *
 * Die Antworten verlassen den Knoten in der Reihenfolge der
 * Anfragen -- eine Antwort, deren Zeit frueher abliefe, wartet auf
 * ihre Vorgaengerin. Das entspricht einem Knoten, der seine
 * Auftraege der Reihe nach abarbeitet, und haelt die Folge an der
 * Senke streng pruefbar.
 */
#ifndef WL_DELAY_MAX_US
#define WL_DELAY_MAX_US 100u          /**< laengste Bearbeitungszeit je Anfrage in us */
#endif

/** Plaetze fuer offene Anfragen je Knoten. Zweierpotenz. */
#define WL_QUEUE 256u

/* ------------------------------------------------------------ */
/* Routen                                                        */
/* ------------------------------------------------------------ */

/*
 * Ausgeglichene Tabelle, Dimensionsfolge je Knoten.
 *
 * Erzeugt durch lokale Suche ueber alle Pfadwahlen mit dem Ziel,
 * den am staerksten belasteten Betriebsmittel-Engpass maximal zu
 * entlasten. Modell (Kapazitaeten aus dem Einzelpfad-Benchmark):
 *
 *   e-cube        156 000 Transaktionen/s, Engpass Kante 0000>0001
 *   ausgeglichen  273 000 Transaktionen/s, Engpass die Ausgaenge
 *                 der Quelle selbst -- das Netzinnere ist dann
 *                 nicht mehr der begrenzende Teil
 *
 * Das Format ist bewusst zeilenweise: Die Auswertung liest die
 * Tabelle aus dieser Datei, statt eine Kopie zu pflegen.
 */
/** Ausgeglichene Routen der Anfragen: Dimensionsfolge je Ziel */
static const uint8_t wl_bal_req[16][4] = {   /* WL_TABELLE_ANFRAGE */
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

/** Ausgeglichene Routen der Antworten: Dimensionsfolge je Knoten */
static const uint8_t wl_bal_resp[16][4] = {  /* WL_TABELLE_ANTWORT */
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
 * Symmetrietest: Dimensionen rotieren
 * ------------------------------------------------------------
 *
 * Jede Umbenennung der Dimensionen ist eine Symmetrie des
 * gerichteten Wuerfels: 0000 bleibt Quelle, 1111 bleibt Senke,
 * Kanten bleiben Kanten. WL_ROT = r benennt Dimension d in
 * (d + r) mod 4 um -- Knoten x wird zu x rotiert um r Bit nach
 * links. Bei r = 3 wird aus 1110 die 0111.
 *
 * Routen, Token und Quell-Links werden mitrotiert; die Wahl der
 * Ziele ist ohnehin gleichverteilt. Jeder Knoten bekommt damit
 * genau die Last, die vorher sein Urbild hatte. Wandert ein Fehler
 * mit, steckt er im Verkehrsmuster bzw. im Code; bleibt er stehen,
 * haengt er an der Position im Aufbau.
 */
#ifndef WL_ROT
#define WL_ROT 0u                     /**< Rotation der Dimensionen, 0..3 (setzt CMake) */
#endif

/**
 * @brief Adresse um r Bit nach links rotieren (4 Bit breit).
 *
 * @param x Adresse.
 * @param r Rotation, 0..3 (wird modulo 4 genommen).
 * @return Rotierte Adresse.
 */
static inline uint wl_rotl(uint x, uint r)
{
    r &= 3u;
    return r ? (((x << r) | (x >> (4u - r))) & 0xfu) : x;
}

/**
 * @brief Anzahl gesetzter Bits einer Adresse.
 *
 * @param x Adresse.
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
 * @brief Route einer Anfrage 0000 -> x, ohne Rotation.
 *
 * @param strategy 0 = e-cube, 1 = ausgeglichene Tabelle.
 * @param x        Zielknoten.
 * @param dims     Ziel fuer die Dimensionsfolge, 4 Eintraege.
 * @return Hop-Zahl, immer popcount(x).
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
 * @brief Route einer Antwort x -> 1111, ohne Rotation.
 *
 * @param strategy 0 = e-cube, 1 = ausgeglichene Tabelle.
 * @param x        Antwortender Knoten.
 * @param dims     Ziel fuer die Dimensionsfolge, 4 Eintraege.
 * @return Hop-Zahl, immer 4 - popcount(x).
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
 * @brief Route einer Anfrage 0000 -> x, mit Rotation WL_ROT.
 *
 * Rotierte Routen: Urbild von x nehmen, dessen Route bestimmen und
 * jede Dimension mitrotieren.
 *
 * @param strategy 0 = e-cube, 1 = ausgeglichene Tabelle.
 * @param x        Zielknoten.
 * @param dims     Ziel fuer die Dimensionsfolge, 4 Eintraege.
 * @return Hop-Zahl.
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
 * @brief Route einer Antwort x -> 1111, mit Rotation WL_ROT.
 *
 * @param strategy 0 = e-cube, 1 = ausgeglichene Tabelle.
 * @param x        Antwortender Knoten.
 * @param dims     Ziel fuer die Dimensionsfolge, 4 Eintraege.
 * @return Hop-Zahl.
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
/* Kompakte Pakete                                               */
/* ------------------------------------------------------------ */

/**
 * @brief Vorlage eines kompakten Pakets: nur die Token.
 *
 * Anders als im Einzelpfad-Benchmark stehen hier GENAU so viele
 * Tokenslots vor der Nutzlast, wie unterwegs verbraucht werden.
 * Am Ziel liegt die Nutzlast damit immer bei Bit 0.
 *
 * Das ist hier keine Bequemlichkeit, sondern zwingend: An der
 * Senke treffen Antworten von vierzehn Knoten mit verschiedenen
 * Hop-Zahlen gemischt ein. Die Senke muesste die Verschiebung
 * kennen, BEVOR sie die Kennung lesen kann, die ihr sagt, von wem
 * das Paket stammt -- ein Zirkel. Mit fester Lage gibt es ihn
 * nicht.
 *
 * @param start Startknoten des Pakets.
 * @param dims  Dimensionsfolge.
 * @param k     Anzahl Kanten.
 * @param local true: am Ziel lokal zustellen (Anfrage); false: der Weg
 *              endet an der Senke, die kein Token verbraucht.
 * @param shift Ziel: Bitposition, an die die Nutzlast gehoert.
 * @return Paketwort mit den Token, Nutzlast noch leer.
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
/* Zufall                                                        */
/* ------------------------------------------------------------ */

/**
 * @brief Xorshift-Zufallszahl.
 *
 * @param s Zustand, wird fortgeschrieben; darf nicht 0 sein.
 * @return Naechste Zufallszahl.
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
 * @brief Gleichverteilt 0..n-1, ohne Division.
 *
 * @param r Zufallszahl (wl_rand()).
 * @param n Obergrenze, ausschliesslich.
 * @return Wert in 0..n-1.
 */
static inline uint wl_below(uint32_t r, uint n)
{
    return (uint) (((uint64_t) r * n) >> 32);
}

/*
 * Nutzlast im Lastbetrieb:
 *
 *   [ADRESSE:4][ART:1][NUMMER:19]
 *
 *   Anfrage  ADRESSE = ZIELknoten, ART = 1
 *   Antwort  ADRESSE = antwortender Knoten, ART = 0
 *
 * Die Zieladresse in der Anfrage kostet nichts und macht jede
 * Fehlleitung sichtbar: Bekommt ein Knoten eine Anfrage mit fremder
 * Adresse, war der Rahmen intakt, nur der Weg falsch. Ist die
 * Adresse Unsinn, ist der Rahmen selbst verrutscht. Vorher trugen
 * alle Anfragen dieselbe 0, und beides sah gleich aus.
 */
#define WL_SEQ_MASK   0x7ffffu        /**< Maske der laufenden Nummer, 19 Bit */
#define WL_KIND_REQ   (1u << 19)      /**< Art-Bit: 1 = Anfrage, 0 = Antwort */

/**
 * @brief Nutzlast einer Anfrage.
 *
 * @param target Zielknoten.
 * @param seq    Nummer der Anfrage an dieses Ziel im Slot.
 * @return [ADRESSE:4][ART=1][NUMMER:19].
 */
static inline uint32_t wl_request_payload(uint target, uint32_t seq)
{
    return ((target & 0xfu) << 20) | WL_KIND_REQ | (seq & WL_SEQ_MASK);
}

/**
 * @brief Nutzlast einer Antwort.
 *
 * @param node Antwortender Knoten.
 * @param seq  Nummer der beantworteten Anfrage.
 * @return [ADRESSE:4][ART=0][NUMMER:19].
 */
static inline uint32_t wl_response_payload(uint node, uint32_t seq)
{
    return ((node & 0xfu) << 20) | (seq & WL_SEQ_MASK);
}

/**
 * @brief Name einer Routing-Strategie fuer die Protokolle.
 *
 * @param s 0 oder 1.
 * @return "e-cube" oder "ausgeglichen".
 */
static inline const char *wl_strategy_name(uint s)
{
    return s ? "ausgeglichen" : "e-cube";
}

#endif /* WORKLOAD_H */
