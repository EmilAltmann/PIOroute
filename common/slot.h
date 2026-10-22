#ifndef SLOT_H
#define SLOT_H

#include <stdint.h>
#include <stdbool.h>

/**
 * @file slot.h
 * @brief Gemeinsamer Zeitplan aller Testmodi: Uhr, Slots, Sendefenster.
 *
 * ============================================================
 * Gemeinsamer Zeitplan aller Testmodi
 * ============================================================
 *
 * Einzelpfad-Benchmark, Lastbetrieb und Knotentest teilen sich
 * dieselbe Uhr und dieselben Slots; sie unterscheiden sich nur darin,
 * was in einem Slot passiert und wie viele Slots ein Durchlauf hat.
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
 */

#ifndef SLOT_MS
#define SLOT_MS        2000u          /**< Laenge eines Slots in ms */
#endif

#ifndef SLOT_START_MS
#define SLOT_START_MS   100u          /**< Neuaufsetzen am Slotanfang in ms */
#endif

#ifndef SLOT_GUARD_MS
#define SLOT_GUARD_MS   400u          /**< Ruhe am Slotende in ms */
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
#ifndef SLOT_EPOCH_MS
#define SLOT_EPOCH_MS  8000u          /**< Vorlauf nach dem Reset bis Slot 0 in ms */
#endif

#define SLOT_SEND_MS   (SLOT_MS - SLOT_START_MS - SLOT_GUARD_MS)  /**< Sendefenster je Slot in ms */

/* ------------------------------------------------------------ */
/* Wo stehen wir?                                                */
/* ------------------------------------------------------------ */

/**
 * @brief Position in der Slotfolge.
 */
typedef struct {
    int32_t  global;        /**< fortlaufende Slotnummer, -1 = Vorlauf */
    uint16_t slot;          /**< global % Slots je Durchlauf */
    uint16_t pass;          /**< global / Slots je Durchlauf */
} slot_pos_t;

/**
 * @brief Slotposition zu einem Zeitpunkt.
 *
 * Gemessen ab dem Nullpunkt der Uhr: bei den Knoten ist das der Reset,
 * bei der Quelle das Loslassen der RUN-Leitung.
 *
 * @param t_us   Zeit in us seit dem Nullpunkt.
 * @param nslots Zahl der Slots je Durchlauf (haengt am Testmodus).
 * @param p      Ziel; im Vorlauf vor Slot 0 ist p->global = -1.
 */
static inline void slot_pos(uint64_t t_us, uint nslots, slot_pos_t *p)
{
    const uint64_t ms = t_us / 1000u;

    if (ms < SLOT_EPOCH_MS) {
        p->global = -1;
        p->slot   = 0;
        p->pass   = 0;
        return;
    }

    const uint64_t g = (ms - SLOT_EPOCH_MS) / SLOT_MS;

    p->global = (int32_t) g;
    p->slot   = (uint16_t) (g % nslots);
    p->pass   = (uint16_t) (g / nslots);
}

/* ------------------------------------------------------------ */
/* Slotgrenzen als absolute Zeitpunkte                           */
/* ------------------------------------------------------------ */

/*
 * slot_pos() teilt durch 64 Bit, und der Cortex-M0+ hat keinen
 * Dividierer -- in der Sendeschleife waeren das mehrere hundert
 * Takte je Paket. Die Grenzen werden deshalb einmal je Slot
 * ausgerechnet; in der Schleife steht dann nur noch ein Vergleich.
 *
 * t0 ist der Nullpunkt der KNOTENUHR. Auf den Knoten ist er 0
 * (time_us_64() zaehlt ab dem Reset); die Quelle setzt ihn auf den
 * Augenblick, in dem sie die RUN-Leitung losliess.
 */

/**
 * @brief Grenzen eines Slots als absolute Zeitpunkte in us.
 */
typedef struct {
    uint64_t end;           /**< Ende des Slots = Neuaufsetzen */
    uint64_t send_a;        /**< Beginn des Sendefensters */
    uint64_t send_b;        /**< Ende des Sendefensters */
    uint32_t begin32;       /**< Slotbeginn, untere 32 Bit (Diagnosezeiten) */
} slot_win_t;

/**
 * @brief Grenzen eines Slots als absolute Zeitpunkte.
 *
 * @param t0     Nullpunkt der Knotenuhr in der Zeitrechnung des Aufrufers
 *               (Knoten: 0, Quelle: Zeitpunkt des Loslassens von RUN).
 * @param global Slotnummer; -1 liefert das Ende des Vorlaufs.
 * @param w      Ziel.
 */
static inline void slot_window(uint64_t t0, int32_t global, slot_win_t *w)
{
    const uint64_t epoch = t0 + (uint64_t) SLOT_EPOCH_MS * 1000u;

    w->end = (global < 0) ? epoch
                          : epoch + ((uint64_t) global + 1u) *
                                    ((uint64_t) SLOT_MS * 1000u);
    w->send_a  = w->end - (uint64_t) (SLOT_SEND_MS + SLOT_GUARD_MS) * 1000u;
    w->send_b  = w->end - (uint64_t) SLOT_GUARD_MS * 1000u;
    w->begin32 = (uint32_t) (w->end - (uint64_t) SLOT_MS * 1000u);
}

/**
 * @brief Liegt ein Zeitpunkt im Sendefenster des Slots?
 *
 * @param w Grenzen des Slots (slot_window()).
 * @param t Zeitpunkt, gleiche Zeitrechnung wie w.
 * @return true zwischen send_a (einschliesslich) und send_b.
 */
static inline bool slot_sending(const slot_win_t *w, uint64_t t)
{
    return t >= w->send_a && t < w->send_b;
}

#endif /* SLOT_H */
