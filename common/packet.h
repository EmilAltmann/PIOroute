#ifndef PACKET_H
#define PACKET_H

/**
 * @file packet.h
 * @brief Paketgeometrie, Routing-Token und Pinbelegung der Links.
 *
 * Paketgeometrie des gerichteten 4D-Hypercubes.
 *
 * JEDER Link fuehrt genau 32 Bit -- unabhaengig von der Hop-Tiefe.
 * Das ist keine Bequemlichkeit, sondern eine harte Anforderung der
 * Eingangsstufe: Sie puffert ein ganzes Paket im ISR und schiebt es
 * anschliessend wieder heraus. Das geht nur ausrichtungsfrei auf,
 * wenn genau 32 Bit hineingehen -- bei kuerzeren Paketen landet die
 * Fuellung vorn statt hinten, und der naechste Knoten laese Nullen
 * als Routing-Token.
 *
 *   [T:2][REST:30]
 *
 * Jeder Knoten verbraucht sein 2-Bit-Token und fuellt hinten zwei
 * Nullen nach, sodass wieder 32 Bit hinausgehen. Nach vier Hops
 * sind alle acht Routenbits aufgebraucht:
 *
 *   [T0:2][T1:2][T2:2][T3:2][PAYLOAD:24]
 *
 * ------------------------------------------------------------
 * Warum das Token knotenrelativ ist
 * ------------------------------------------------------------
 *
 * Zwei Bit reichen nicht fuer vier Dimensionen PLUS lokale
 * Zustellung. Sie reichen aber fuer die Ziele, die ein einzelner
 * Knoten tatsaechlich hat: Ein Transitknoten mit k Eingaengen hat
 * 4-k Ausgaenge, also hoechstens drei, plus LOCAL -- macht vier.
 *
 * Das Token indiziert deshalb die Zielliste DIESES Knotens:
 * aufsteigend die Dimensionen, in denen sein Adressbit 0 ist,
 * danach LOCAL.
 *
 *   Knoten 0001 (Ausgaenge D1,D2,D3):  0=D1 1=D2 2=D3 3=LOCAL
 *   Knoten 0011 (Ausgaenge D2,D3):     0=D2 1=D3 2=LOCAL
 *   Knoten 0111 (Ausgang D3):          0=D3 1=LOCAL
 *   Knoten 0000 (Quelle, alle vier):   0=D0 1=D1 2=D2 3=D3
 *
 * Die Quelle kennt die Topologie und baut die Route entsprechend.
 * Der Preis ist, dass die Routenerzeugung die Knotenadressen
 * entlang des Pfades kennen muss -- das tut sie ohnehin.
 *
 * Der Gewinn: die Sprungtabelle im Router schrumpft von acht auf
 * vier Eintraege. Ohne diese vier Instruktionen passt der Knoten
 * mit drei Ausgaengen nicht in einen PIO-Block.
 */

#define SOURCE_ADDRESS      0x0u      /**< Adresse der Quelle */
#define SINK_ADDRESS        0xFu      /**< Adresse der Senke */

#define PACKET_TOTAL_BITS   32        /**< Bit je Paket auf jedem Link */
#define TOKEN_BITS          2         /**< Bit je Routing-Token */
#define CUBE_DIMENSIONS     4         /**< Dimensionen des Wuerfels */

/** Alle Links fuehren die volle Paketlaenge. */
#define LINK_BITS           PACKET_TOTAL_BITS

/** Was nach allen vier Hops uebrig bleibt. */
#define PAYLOAD_BITS \
    (PACKET_TOTAL_BITS - TOKEN_BITS * CUBE_DIMENSIONS)

/**
 * Was die Eingangsstufe auf den internen Link gibt: das Paket plus
 * die Fuellbits, die der Router hinten wieder anhaengt.
 */
#define RELAY_BITS (LINK_BITS + TOKEN_BITS)

/**
 * @brief Dreht die beiden Bits eines Routing-Tokens.
 *
 * Das Token laeuft MSB-first ueber die Leitung, weil der Empfaenger
 * per Shift-left aufbaut und es so in den unteren Bits landet --
 * dort, wo OUT PC es direkt als Sprungtabellenindex nimmt. Alles
 * andere laeuft LSB-first, deshalb muss das Token beim Erzeugen
 * gedreht werden.
 *
 * @param token Token-Index 0..3.
 * @return Das Token mit vertauschten Bits, so wie es ins Paketwort gehoert.
 */
static inline uint32_t reverse_token(uint32_t token)
{
    return
        ((token & 0x1u) << 1) |
        ((token & 0x2u) >> 1);
}

/**
 * Zielliste eines Knotens: Index -> Dimension, oder LOCAL_TARGET.
 * Ergibt sich allein aus der Adresse.
 */
#define LOCAL_TARGET 0xFFu

/**
 * @brief Ziel eines Tokens an einem Knoten.
 *
 * Die Zielliste ergibt sich allein aus der Adresse: aufsteigend die
 * Dimensionen, in denen das Adressbit 0 ist, danach LOCAL.
 *
 * @param address Adresse des Knotens.
 * @param token   Token-Index 0..3.
 * @return Dimension des Ausgangs, oder ::LOCAL_TARGET fuer lokale
 *         Zustellung (der erste Index hinter den Ausgaengen).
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

    return LOCAL_TARGET;    /* erster Index hinter den Ausgaengen */
}

/**
 * @brief Welcher Token-Index fuehrt von einem Knoten in eine Dimension?
 *
 * Ausgaenge sind die noch nicht gesetzten Bits, aufsteigend
 * gezaehlt -- dieselbe Regel wie in der Sprungtabelle des Routers.
 *
 * @param addr Adresse des Knotens vor der Kante.
 * @param dim  Dimension der Kante; das Adressbit muss 0 sein.
 * @return Token-Index 0..2, oder ::CUBE_DIMENSIONS, wenn dim kein
 *         Ausgang dieses Knotens ist.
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

    return CUBE_DIMENSIONS;     /* unerreichbar */
}

/**
 * @brief Token, das an einem Knoten zur lokalen Zustellung fuehrt.
 *
 * @param address Adresse des Knotens.
 * @return Anzahl seiner Ausgaenge -- LOCAL folgt direkt dahinter.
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
 * @brief Bitumkehr eines 32-Bit-Worts in konstanter Zeit.
 *
 * Der Router baut seinen ISR per Shift-LEFT auf, das erste
 * empfangene Bit liegt also oben. Die Schleifenvariante kostet
 * rund 130 Takte -- bei 55000 Paketen je Sekunde ist der
 * Empfaenger damit spuerbar mit Rechnen statt mit Empfangen
 * beschaeftigt, und genau das wuerde die Messung verfaelschen.
 *
 * @param v Wort.
 * @return v mit umgekehrter Bitreihenfolge.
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
 * @brief Adresse als vier Ziffern, z.B. "0110".
 *
 * @param addr Adresse 0..15.
 * @param buf  Ziel, mindestens 5 Zeichen.
 */
static inline void addr_str(uint addr, char *buf)
{
    for (int b = CUBE_DIMENSIONS - 1; b >= 0; --b) {
        *buf++ = ((addr >> b) & 1u) ? '1' : '0';
    }
    *buf = '\0';
}

/*
 * Pinbelegung eines Links. Jede gerichtete Verbindung belegt vier
 * aufeinanderfolgende GPIOs; Dimension d liegt bei
 * LINK_PIN_BASE + 4 * d.
 *
 *   +0  DATA     vom Sender
 *   +1  STROBE   vom Sender
 *   +2  SELECT   vom Sender, rahmt das Paket
 *   +3  READY    vom Empfaenger
 *
 * Auf der Empfangsseite werden alle vier Pins benutzt. Auf der
 * Sendeseite eines Transitknotens teilen sich die Ausgaenge DATA
 * und STROBE (sonst passte die Bitschleife nicht in den Router);
 * dort sind nur SELECT und READY dimensionsspezifisch.
 */
#define LINK_PIN_BASE   2             /**< GPIO des ersten Pins von Dimension 0 */
#define LINK_PIN_STRIDE 4             /**< Pins je Link */

/**
 * @brief GPIO-Nummern eines Links in Dimension d.
 *
 * LINK_DATA, LINK_STROBE, LINK_SELECT und LINK_READY liefern die vier
 * aufeinanderfolgenden Pins des kanonischen Blocks (siehe oben).
 */
#define LINK_DATA(d)   (LINK_PIN_BASE + LINK_PIN_STRIDE * (d))
#define LINK_STROBE(d) (LINK_DATA(d) + 1)  /**< STROBE-Pin des Links in Dimension d */
#define LINK_SELECT(d) (LINK_DATA(d) + 2)  /**< SELECT-Pin des Links in Dimension d */
#define LINK_READY(d)  (LINK_DATA(d) + 3)  /**< READY-Pin des Links in Dimension d */

#endif /* PACKET_H */
