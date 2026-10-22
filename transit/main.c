#include <stdio.h>
#include <stdint.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/stdio_usb.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "input_stage.pio.h"
#include "injector.pio.h"
#include "cube_router.pio.h"
#include "link_config.h"
#include "packet.h"
#include "bench.h"
#include "workload.h"
#include "nodetest.h"

#ifndef WORKLOAD_MODE
#define WORKLOAD_MODE 0
#endif
#ifndef NODETEST_MODE
#define NODETEST_MODE 0
#endif

/*
 * Transitknoten des gerichteten 4D-Hypercubes.
 *
 * EIN Firmware-Image fuer alle Transitknoten. Die Knotenadresse
 * bestimmt, welche Dimensionen Ein- und welche Ausgang sind; alles
 * Uebrige leitet sich daraus ab und wird zur Laufzeit in das
 * PIO-Programm gepatcht.
 *
 *   PIO0  k Eingangsstufen (gemeinsames Programm, Token-Ring)
 *         plus 4-k Einspeiser -- zusammen vier SMs; ungefuettert
 *         reicht ein Einspeiser nur den Token weiter
 *   PIO1  der Router, der auch lokal zustellt
 *
 * ------------------------------------------------------------
 * Pinbelegung
 * ------------------------------------------------------------
 *
 * Eingaenge benutzen den kanonischen 4-Pin-Block ihrer Dimension
 * (siehe packet.h). Ausgaenge koennen das nicht: Sie teilen sich
 * DATA und STROBE, damit im Router eine einzige Bitschleife
 * genuegt. Von ihrem Block bleibt daher nur READY.
 *
 *   2..17   kanonische Bloecke je Dimension
 *   18..20  SELECT je Ausgang        (SET-Gruppe, zusammenhaengend)
 *   21,22   INT_DATA, INT_STROBE     (intern)
 *   26,27   INT_READY, OUT_STROBE    (Side-Set-Paar)
 *   28      OUT_DATA
 *
 * Eine Verbindung entlang Dimension d von Knoten A nach B lautet
 * damit:
 *
 *   A.28          -> B.LINK_DATA(d)
 *   A.27          -> B.LINK_STROBE(d)
 *   A.SEL[i]      -> B.LINK_SELECT(d)     i = Index von d unter As Ausgaengen
 *   B.LINK_READY(d) -> A.LINK_READY(d)    beidseitig dieselbe Pinnummer
 */

#ifndef NODE_ADDRESS
#define NODE_ADDRESS 0x3    /* 0011: Eingaenge D0,D1 -- Ausgaenge D2,D3 */
#endif

enum {
    PIN_SEL_BASE    = 18,   /* SET-Gruppe, bis zu drei Ausgaenge */
    PIN_INT_DATA    = 21,
    PIN_INT_STROBE  = 22,
    PIN_INT_READY   = 26,   /* Side-Set-Bit 0 des Routers */
    PIN_OUT_STROBE  = 27,   /* Side-Set-Bit 1 des Routers */
    PIN_OUT_DATA    = 28,

    /*
     * Der gemeinsame Relay-Teil traegt Side-Set-Bits der
     * Eingangsstufe. Der Einspeiser muss dieselbe Side-Set-FORM
     * konfigurieren, sonst laese die State-Machine sie als Delay.
     *
     * Der Pin selbst ist bei ihm bedeutungslos -- die Pindir wird
     * nie auf Ausgang gesetzt, die Schreibzugriffe verpuffen also.
     * Er zeigt trotzdem bewusst auf die Onboard-LED: Die liegt
     * nicht am Stiftleisten-Rand und kann deshalb nie mit einer
     * Verdrahtung kollidieren. Frueher stand hier GP1 -- harmlos,
     * solange dort nichts lag, aber genau dort liegt jetzt der
     * UART zum Sammler.
     */
    PIN_INJECT_SIDESET = 25
};

#define TOKEN_IRQ 0

/* Aus der Adresse abgeleitet. */
static uint input_dim[CUBE_DIMENSIONS];
static uint output_dim[CUBE_DIMENSIONS];
static uint input_count;
static uint output_count;

static void derive_topology(void)
{
    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        if ((NODE_ADDRESS >> d) & 1u) {
            input_dim[input_count++] = d;
        } else {
            output_dim[output_count++] = d;
        }
    }
}

static void wait_for_console(void)
{
    /*
     * Nur kurz warten.
     *
     * Die Berichte laufen ohnehin ueber UART, und nach einem
     * Wuerfel-Reset muessen die Knoten ZUERST bereit sein -- die
     * Quelle wartet danach nur wenige Sekunden, bevor sie wieder
     * sendet. Acht Sekunden pro Knoten waeren da die Bremse.
     */
    const absolute_time_t deadline = make_timeout_time_ms(1500);

    while (!stdio_usb_connected() &&
           absolute_time_diff_us(get_absolute_time(), deadline) > 0) {
        sleep_ms(50);
    }

    sleep_ms(600);
}

/*
 * PC-Karte der Eingangsstufe -- zum Lesen der Felder pc_fehler und
 * pc_ende in WLNODE und NTDUT (Kodierung siehe wl_pcs):
 *   0        wartet auf den eigenen Token   (Ruhe)
 *   1        prueft SELECT
 *   2, 3     reicht den Token weiter        (Ruhe)
 *   5        mitten im Paket, wartet auf ein Strobe
 *   12, 15   wartet auf den Router (interner Link)
 *   23       gibt den Token nach dem Relay zurueck
 *
 * Im Leerlauf kreisen alle Stufen zwischen 0 und 3, weil der
 * Token umlaeuft. Der Router steht dann auf 6.
 */

/*
 * ============================================================
 * Was sich die beiden Kerne teilen
 * ============================================================
 *
 * Kern 0 schreibt, Kern 1 liest -- mehr nicht. Es braucht kein
 * Schloss: Auf dem Cortex-M0+ sind ausgerichtete 32-Bit-Zugriffe
 * unteilbar, ein Leser sieht also immer entweder den alten oder den
 * neuen Wert, nie eine Mischung. Fuer Statistik genuegt das.
 *
 * volatile ist dagegen noetig, sonst haelt der Uebersetzer die
 * Zaehler in Registern von Kern 0 und Kern 1 saehe nie eine
 * Aenderung.
 */

/*
 * Router laden -- mit gepatchter Sprungtabelle und gepatchten
 * READY-Leitungen.
 *
 * Die vier Tabelleneintraege und die drei WAIT-Instruktionen sind
 * das Einzige, was sich zwischen Transitknoten unterscheidet.
 * Deshalb wird das Programm hier kopiert und angepasst, statt fuer
 * jede Adresse eine eigene Variante zu uebersetzen.
 */
static uint load_router(PIO pio)
{
    static uint16_t patched[32];

    static const uint16_t forward_offset[3] = {
        cube_router_offset_forward_a,
        cube_router_offset_forward_b,
        cube_router_offset_forward_c
    };

    for (uint i = 0; i < cube_router_program.length; ++i) {
        patched[i] = cube_router_program_instructions[i];
    }

    /*
     * Sprungtabelle. Token < output_count zeigt auf den passenden
     * Ausgangspfad, das darauffolgende Token auf die lokale
     * Zustellung.
     *
     * ------------------------------------------------------------
     * Ungueltige Token muessen die Nutzlast trotzdem verbrauchen
     * ------------------------------------------------------------
     *
     * Frueher zeigten die restlichen Eintraege zurueck auf entry.
     * Das sollte das Paket verwerfen, verwarf aber nur das TOKEN:
     * Die uebrigen 32 Bit lagen weiter auf dem internen Link, und
     * entry las prompt zwei Nutzlastbits als naechstes Token. Damit
     * war die Bitausrichtung des internen Links DAUERHAFT zerstoert
     * -- ein einziges verrutschtes Token beim Einschalten genuegte,
     * und der Knoten leitete von da an alles fehl.
     *
     * Betroffen waren nur Knoten mit weniger als drei Ausgaengen,
     * denn nur dort gibt es ueberhaupt ungueltige Eintraege: bei
     * einem Ausgang sind es zwei von vier.
     *
     * Ein ungueltiges Token zeigt deshalb jetzt auf die lokale
     * Zustellung. Dieser Pfad verbraucht genau die 32 Bit, die noch
     * anliegen -- die Ausrichtung bleibt erhalten, der Knoten faengt
     * sich nach dem naechsten Paket wieder, und das kaputte Paket
     * landet sichtbar bei der CPU statt still im Netz.
     */
    for (uint t = 0; t < 4; ++t) {
        uint16_t target;

        if (t < output_count) {
            target = forward_offset[t];
        } else if (t == output_count) {
            target = cube_router_offset_local_deliver;
        } else {
            target = cube_router_offset_local_deliver;
        }

        /* Ein unbedingtes JMP ist schlicht die Zieladresse. */
        patched[cube_router_offset_jump_table + t] = target;
    }

    /*
     * READY-Leitung je Ausgangspfad. Nur die unteren fuenf Bit der
     * WAIT-Instruktion tragen die GPIO-Nummer.
     */
    for (uint i = 0; i < output_count; ++i) {
        /* +1: Der Pfad setzt erst SELECT, danach steht das WAIT. */
        const uint16_t addr = forward_offset[i] + 1u;

        patched[addr] = (patched[addr] & (uint16_t) ~0x1Fu) |
                        (uint16_t) LINK_READY(output_dim[i]);
    }

    /*
     * Die gepatchte Tabelle ausgeben.
     *
     * Sprungtabelle und WAIT-Ziele sind das Einzige, was sich
     * zwischen Knoten unterscheidet -- und beides entsteht zur
     * Laufzeit. Steht hier etwas Falsches, sucht man sonst ewig in
     * der Verdrahtung.
     */
    printf("Router-Sprungtabelle:");
    for (uint t = 0; t < 4; ++t) {
        printf(" [%u]=%u", t,
               (unsigned) patched[cube_router_offset_jump_table + t]);
    }
    printf("   (a=%u b=%u c=%u local=%u)\n",
           (unsigned) cube_router_offset_forward_a,
           (unsigned) cube_router_offset_forward_b,
           (unsigned) cube_router_offset_forward_c,
           (unsigned) cube_router_offset_local_deliver);

    printf("Warte-GPIO je Ausgang:");
    for (uint i = 0; i < output_count; ++i) {
        printf(" T%u->D%u=GP%u", i, output_dim[i],
               (unsigned) (patched[forward_offset[i] + 1u] & 0x1Fu));
    }
    printf("\n");

    pio_program_t prog = cube_router_program;
    prog.instructions = patched;

    return pio_add_program(pio, &prog);
}

static void init_router(PIO pio, uint sm, uint offset)
{
    pio_sm_config config =
        cube_router_program_get_default_config(offset);

    /* IN-Basis = INT_DATA, "wait 1 pin 1" trifft INT_STROBE. */
    sm_config_set_in_pins(&config, PIN_INT_DATA);

    /* Side-Set = INT_READY (Bit 0) und OUT_STROBE (Bit 1). */
    sm_config_set_sideset_pins(&config, PIN_INT_READY);

    sm_config_set_out_pins(&config, PIN_OUT_DATA, 1);

    /* SET steuert die SELECT-Leitungen als zusammenhaengende Gruppe. */
    sm_config_set_set_pins(&config, PIN_SEL_BASE, 3);

    /* Shift-left, damit das Token in den unteren Bits landet. */
    sm_config_set_in_shift(&config, false, false, 32);
    sm_config_set_out_shift(&config, true, false, 32);

    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    pio_gpio_init(pio, PIN_INT_READY);
    pio_gpio_init(pio, PIN_OUT_STROBE);
    pio_gpio_init(pio, PIN_OUT_DATA);

    for (uint i = 0; i < 3; ++i) {
        pio_gpio_init(pio, PIN_SEL_BASE + i);
    }

    pio_sm_set_consecutive_pindirs(pio, sm, PIN_SEL_BASE, 3, true);
    pio_sm_set_consecutive_pindirs(pio, sm, PIN_INT_READY, 2, true);
    pio_sm_set_consecutive_pindirs(pio, sm, PIN_OUT_DATA, 1, true);
    pio_sm_set_consecutive_pindirs(pio, sm, PIN_INT_DATA, 2, false);

    pio_sm_set_pins_with_mask(
        pio, sm, 0,
        (7u << PIN_SEL_BASE)   |
        (1u << PIN_INT_READY)  |
        (1u << PIN_OUT_STROBE) |
        (1u << PIN_OUT_DATA)
    );

    pio_sm_init(pio, sm, offset + cube_router_offset_entry, &config);
    pio_sm_set_enabled(pio, sm, true);
}

static void init_input_stage(PIO pio, uint sm, uint offset, uint dim)
{
    const uint pin_data  = LINK_DATA(dim);
    const uint pin_ready = LINK_READY(dim);

    pio_sm_config config =
        input_stage_program_get_default_config(offset);

    /* IN-Basis = DATA; pin 1 = STROBE. */
    sm_config_set_in_pins(&config, pin_data);

    /*
     * JMP PIN prueft das eigene SELECT.
     *
     * Nicht ueber die IN-Gruppe, sondern ueber die eigene
     * jmp_pin-Konfiguration: die Stufe muss SELECT pollen koennen,
     * waehrend sie den Arbitrierungs-Token haelt, und dafuer
     * braucht es einen Sprung statt eines Waits.
     */
    sm_config_set_jmp_pin(&config, LINK_SELECT(dim));

    /* Side-Set = eigenes READY. */
    sm_config_set_sideset_pins(&config, pin_ready);

    /* OUT und SET zeigen bei allen Stufen auf den internen Link. */
    sm_config_set_out_pins(&config, PIN_INT_DATA, 1);
    sm_config_set_set_pins(&config, PIN_INT_STROBE, 1);

    /*
     * Beide Richtungen shift-right: dann liegt das erste empfangene
     * Bit auf Position 0 und wird beim Herausschieben zuerst wieder
     * abgeholt. Nur so bleibt die Reihenfolge erhalten -- und das
     * geht ausschliesslich bei genau 32 Bit auf.
     */
    sm_config_set_in_shift(&config, true, false, 32);
    sm_config_set_out_shift(&config, true, false, 32);

    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    pio_gpio_init(pio, pin_ready);
    pio_gpio_init(pio, PIN_INT_DATA);
    pio_gpio_init(pio, PIN_INT_STROBE);

    pio_sm_set_consecutive_pindirs(pio, sm, pin_data, 3, false);
    pio_sm_set_consecutive_pindirs(pio, sm, pin_ready, 1, true);
    pio_sm_set_consecutive_pindirs(pio, sm, PIN_INT_DATA, 2, true);

    pio_sm_set_pins_with_mask(
        pio, sm, 0,
        (1u << pin_ready) |
        (1u << PIN_INT_DATA) |
        (1u << PIN_INT_STROBE)
    );

    /* Start erst, wenn der Token im Ring ist -- siehe main(). */
    pio_sm_init(pio, sm, offset, &config);
}

/*
 * Einspeiser laden.
 *
 * Sein letzter Sprung zeigt in den gemeinsamen Relay-Teil der
 * Eingangsstufe. Dessen Adresse steht erst nach dem Laden fest,
 * deshalb wird die Instruktion direkt im Instruktionsspeicher
 * ueberschrieben -- nicht im Quellarray. Grund: pio_add_program
 * relociert JMP-Ziele automatisch um den Ladeoffset, was ein
 * vorab gepatchtes absolutes Ziel wieder verschieben wuerde.
 */
static uint load_injector(PIO pio, uint input_offset)
{
    const uint offset = pio_add_program(pio, &injector_program);

    pio->instr_mem[offset + injector_program.length - 1] =
        pio_encode_jmp(input_offset +
                       input_stage_offset_relay_prologue);

    return offset;
}

static void init_injector(
    PIO pio,
    uint sm,
    uint offset,
    uint input_offset
) {
    pio_sm_config config =
        injector_program_get_default_config(offset);

    /* Wie die Eingangsstufe: OUT und SET auf den internen Link. */
    sm_config_set_out_pins(&config, PIN_INT_DATA, 1);
    sm_config_set_set_pins(&config, PIN_INT_STROBE, 1);
    sm_config_set_out_shift(&config, true, false, 32);

    /*
     * "Habe ich Arbeit?" -- X wird alles Einsen, solange die
     * TX-FIFO weniger als ein Wort enthaelt.
     */
    sm_config_set_mov_status(&config, STATUS_TX_LESSTHAN, 1);

    sm_config_set_sideset_pins(&config, PIN_INJECT_SIDESET);

    /*
     * Nach dem gemeinsamen Relay zurueck in den EIGENEN Vorspann,
     * nicht in die Eingangsstufe.
     */
    sm_config_set_wrap(&config, offset,
                       input_offset + input_stage_program.length - 1);

    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    pio_sm_init(pio, sm, offset, &config);
}

/*
 * ============================================================
 * Einzelpfad-Benchmark -- Transitknoten
 * ============================================================
 *
 * Jeder Transitknoten hat in jedem Slot genau eine von drei
 * Rollen, und er leitet sie allein aus seiner Uhr ab:
 *
 *   Sender      der Pfad beginnt hier -- einspeisen, so schnell
 *               es geht
 *   Empfaenger  der Pfad endet hier -- lokal zugestellte Pakete
 *               zaehlen und auf Lueckenlosigkeit pruefen
 *   Durchgang   weder noch. Liegt er auf dem Weg, arbeitet die
 *               PIO ohne die CPU; liegt er daneben, darf bei ihm
 *               NICHTS ankommen.
 *
 * Der dritte Fall ist der wertvollste: Ein Knoten, der fremden
 * Verkehr zugestellt bekommt, meldet das als BENCHSTRAY mitsamt
 * der Absenderkennung. Genau diese Diagnose hat zuletzt Tage
 * gekostet, weil sie aus Indizien zusammengesetzt werden musste.
 */

static volatile uint32_t bench_rep_seq;
static volatile uint16_t bench_rep_slot;
static volatile uint16_t bench_rep_pass;
static volatile uint8_t  bench_rep_role;     /* 1 Sender, 2 Empfaenger */
static volatile uint32_t bench_rep_rx;
static volatile uint32_t bench_rep_maxseq;
static volatile uint32_t bench_rep_gaps;
/*
 * Die ERSTE gesehene Sequenznummer.
 *
 * Sie trennt zwei Verlustarten, die in einer blossen Zahl gleich
 * aussehen: Steht dort 0, begann der Strom lueckenlos und was
 * fehlt, ging unterwegs verloren. Steht dort etwas anderes, hat
 * der Empfaenger den Anfang des Slots verpasst -- ein Problem der
 * Synchronisation, nicht der Uebertragung.
 */
static volatile int32_t  bench_rep_first;
static volatile uint32_t bench_rep_sent;
static volatile uint32_t bench_rep_full;
static volatile uint32_t bench_rep_loops;
static volatile uint32_t bench_rep_stray;
static volatile uint32_t bench_rep_stray_mask;

typedef struct {
    uint32_t rx;
    uint32_t maxseq;
    uint32_t gaps;
    uint32_t lastseq;
    uint32_t stray;
    uint32_t stray_mask;
    int32_t  firstseq;      /* -1 = noch nichts gesehen */
    bool     first;
} bench_rx_t;

static void bench_core1(void)
{
    uint32_t seen = 0;

    while (true) {
        const uint32_t s = bench_rep_seq;

        if (s != seen) {
            bench_path_t p;
            char weg[32], von[8], nach[8];

            seen = s;

            bench_path_at(bench_rep_slot, &p);
            bench_path_str(&p, weg);
            bench_addr_str(p.start, von);
            bench_addr_str(p.target, nach);

            if (bench_rep_role == 1u) {
                printf("BENCHTX slot=%u durchlauf=%u von=%s nach=%s "
                       "weg=%s hops=%u gesendet=%lu stau=%lu "
                       "takte=%lu\n",
                       (unsigned) bench_rep_slot,
                       (unsigned) bench_rep_pass,
                       von, nach, weg, (unsigned) p.hops,
                       (unsigned long) bench_rep_sent,
                       (unsigned long) bench_rep_full,
                       (unsigned long) bench_rep_loops);
            } else if (bench_rep_role == 2u) {
                /*
                 * gesendet folgt aus dem groessten gesehenen
                 * Zaehler -- der Sender beginnt in jedem Slot bei
                 * null. Damit steht der Verlust ohne Absprache
                 * zwischen beiden Seiten fest.
                 */
                printf("BENCH slot=%u durchlauf=%u von=%s nach=%s "
                       "weg=%s hops=%u empfangen=%lu gesendet=%lu "
                       "luecken=%lu erste=%ld\n",
                       (unsigned) bench_rep_slot,
                       (unsigned) bench_rep_pass,
                       von, nach, weg, (unsigned) p.hops,
                       (unsigned long) bench_rep_rx,
                       (unsigned long) (bench_rep_rx
                                        ? bench_rep_maxseq + 1u : 0u),
                       (unsigned long) bench_rep_gaps,
                       (long) bench_rep_first);
            }

            if (bench_rep_stray) {
                char hier[8];

                bench_addr_str(NODE_ADDRESS, hier);

                printf("BENCHSTRAY slot=%u knoten=%s weg=%s n=%lu "
                       "kennungen=%04lx\n",
                       (unsigned) bench_rep_slot, hier, weg,
                       (unsigned long) bench_rep_stray,
                       (unsigned long) bench_rep_stray_mask);
            }
        }

        tight_loop_contents();
    }
}

/*
 * Alles neu aufsetzen -- Eingangsstufen, Einspeiser, Router und
 * der Arbitrierungs-Token.
 *
 * Das ist der Kern des Verfahrens. Bisher vergiftete ein einmal
 * verkeilter Knoten jede spaetere Messung, und nur ein
 * Wuerfel-Reset mit drei Sekunden Anlauf half. Hier genuegen
 * Mikrosekunden, weil der Slot mit einem beweisbar leeren Netz
 * beginnt: Der vorige Sender schweigt seit GUARD Millisekunden,
 * es ist also nichts unterwegs, das zerrissen werden koennte.
 *
 * Damit ist jeder Slot eine eigenstaendige Messung. Ein Fehler in
 * Slot 40 verfaelscht Slot 41 nicht mehr.
 */
static void bench_rearm(
    uint input_offset, uint relay_offset, uint router_offset
) {
    for (uint sm = 0; sm < 4; ++sm) {
        pio_sm_set_enabled(pio0, sm, false);
    }
    pio_sm_set_enabled(pio1, 0, false);

    for (uint sm = 0; sm < 4; ++sm) {
        pio_sm_clear_fifos(pio0, sm);
        pio_sm_restart(pio0, sm);
    }

    pio_sm_clear_fifos(pio1, 0);
    pio_sm_restart(pio1, 0);

    /* Leitungen in die Ruhestellung, wie beim Kaltstart. */
    pio_sm_set_pins_with_mask(
        pio1, 0, 0,
        (7u << PIN_SEL_BASE)   |
        (1u << PIN_INT_READY)  |
        (1u << PIN_OUT_STROBE) |
        (1u << PIN_OUT_DATA)
    );

    for (uint i = 0; i < input_count; ++i) {
        pio_sm_set_pins_with_mask(
            pio0, i, 0,
            (1u << LINK_READY(input_dim[i])) |
            (1u << PIN_INT_DATA) |
            (1u << PIN_INT_STROBE)
        );
    }

    /*
     * Einsprungpunkte. Nach pio_sm_set_pins_with_mask, denn das
     * fuehrt selbst Instruktionen auf der SM aus.
     */
    pio_sm_exec(pio1, 0,
                pio_encode_jmp(router_offset + cube_router_offset_entry));

    for (uint i = 0; i < input_count; ++i) {
        pio_sm_exec(pio0, i, pio_encode_jmp(input_offset));
    }

    for (uint sm = input_count; sm < 4; ++sm) {
        pio_sm_exec(pio0, sm, pio_encode_jmp(relay_offset));
    }

    /*
     * Genau EIN Token im Ring.
     *
     * Erst alle acht Flags loeschen: Bliebe eines aus der letzten
     * Runde stehen, haetten zwei Stufen gleichzeitig Zugriff auf
     * den internen Link -- und der Ring als Mutex waere still
     * kaputt, statt laut.
     */
    for (uint i = 0; i < 8; ++i) {
        pio_interrupt_clear(pio0, i);
    }

    pio_sm_exec(pio0, 0, pio_encode_irq_set(false, TOKEN_IRQ));

    pio_sm_set_enabled(pio1, 0, true);

    for (uint sm = 0; sm < 4; ++sm) {
        pio_sm_set_enabled(pio0, sm, true);
    }
}

/* Lokal zugestellte Pakete abholen und einsortieren. */
static void bench_drain(
    const bench_path_t *p, bool is_rx, uint shift, bench_rx_t *s
) {
    while (!pio_sm_is_rx_fifo_empty(pio1, 0)) {
        const uint32_t raw = pio_sm_get(pio1, 0);

        const uint32_t payload =
            (bench_reverse32(raw) >> shift) &
            ((1u << PAYLOAD_BITS) - 1u);

        const uint marker = (payload >> 20) & 0xfu;

        if (!is_rx || marker != p->start) {
            s->stray++;
            s->stray_mask |= 1u << marker;
            continue;
        }

        const uint32_t seq = payload & 0x0fffffu;

        if (s->first) {
            s->firstseq = (int32_t) seq;
        } else if (seq != ((s->lastseq + 1u) & 0x0fffffu)) {
            s->gaps++;
        }

        s->first   = false;
        s->lastseq = seq;

        if (seq > s->maxseq) {
            s->maxseq = seq;
        }

        s->rx++;
    }
}

static void bench_run(
    uint input_offset, uint relay_offset, uint router_offset
) {
    const uint inject_sm = input_count;

    bench_path_t path = { 0 };
    bench_time_t now;
    bench_rx_t   st = { 0, 0, 0, 0, 0, 0, -1, true };

    bool    is_tx = false;
    bool    is_rx = false;
    uint    shift = 0;
    int32_t cur   = -2;

    uint32_t seq = 0, full = 0, loops = 0;

    uint64_t slot_end = 0;
    uint64_t send_a   = 0;
    uint64_t send_b   = 0;

    printf("Einzelpfad-Benchmark: %u Pfade (Selbstpruefung %u), "
           "Slot %u ms.\n",
           (unsigned) BENCH_PATHS, bench_count(),
           (unsigned) BENCH_SLOT_MS);
    printf("Einspeise-SM %u, Kennung dieses Knotens %x.\n",
           inject_sm, (unsigned) NODE_ADDRESS);

    multicore_launch_core1(bench_core1);

    while (true) {
        const uint64_t t = time_us_64();

        if (t >= slot_end) {
            /*
             * Zuerst leeren, dann abrechnen: Was jetzt noch in der
             * FIFO liegt, gehoert zum ABGELAUFENEN Slot.
             */
            bench_drain(&path, is_rx, shift, &st);

            if (cur >= 0 && (is_tx || is_rx || st.stray)) {
                bench_rep_slot   = (uint16_t) (cur % (int32_t) BENCH_PATHS);
                bench_rep_pass   = (uint16_t) (cur / (int32_t) BENCH_PATHS);
                bench_rep_role   = is_tx ? 1u : (is_rx ? 2u : 0u);
                bench_rep_rx     = st.rx;
                bench_rep_maxseq = st.maxseq;
                bench_rep_gaps   = st.gaps;
                bench_rep_sent   = seq;
                bench_rep_full   = full;
                bench_rep_loops  = loops;
                bench_rep_stray  = st.stray;
                bench_rep_stray_mask = st.stray_mask;
                bench_rep_first  = st.firstseq;
                bench_rep_seq++;
            }

            bench_now(t, &now);

            bench_rearm(input_offset, relay_offset, router_offset);

            cur   = now.global;
            seq   = 0;
            full  = 0;
            loops = 0;

            st.rx = 0; st.maxseq = 0; st.gaps = 0;
            st.lastseq = 0; st.stray = 0; st.stray_mask = 0;
            st.firstseq = -1; st.first = true;

            const bool valid = (now.global >= 0) &&
                               bench_path_at(now.slot, &path);

            is_tx = valid && (path.start  == (uint8_t) NODE_ADDRESS);
            is_rx = valid && (path.target == (uint8_t) NODE_ADDRESS);
            shift = valid ? bench_payload_shift(&path) : 0u;

            slot_end = bench_slot_end_us(0, now.global);
            send_a   = bench_send_start_us(slot_end);
            send_b   = bench_send_end_us(slot_end);

            continue;
        }

        if (is_tx && t >= send_a && t < send_b) {
            loops++;

            if (pio_sm_is_tx_fifo_full(pio0, inject_sm)) {
                full++;
            } else {
                pio_sm_put(pio0, inject_sm,
                           bench_build(&path,
                                       bench_payload(NODE_ADDRESS, seq)));
                seq++;
            }
        }

        bench_drain(&path, is_rx, shift, &st);
    }
}


/*
 * ============================================================
 * Lastbetrieb -- Transitknoten als Server
 * ============================================================
 *
 * Kern 0 macht drei Dinge reihum, keines davon blockierend:
 *
 *   1. lokal zugestellte Anfragen abholen und mit einer
 *      zufaelligen Faelligkeit in die Warteschlange stellen
 *   2. die aelteste faellige Antwort einspeisen, sofern der
 *      Einspeiser Platz hat
 *   3. an der Slotgrenze abrechnen und neu aufsetzen
 *
 * Nebenbei leitet die PIO weiter, was nur durchlaeuft -- ohne die
 * CPU. Genau dort entsteht die Konkurrenz: Der Einspeiser bekommt
 * den internen Link nur, wenn der Token bei ihm vorbeikommt, und
 * muss ihn mit den Eingangsstufen teilen.
 *
 * "warte" ist die Zeit von der Faelligkeit einer Antwort bis zu
 * ihrer Uebergabe an den Einspeiser. Bei leerem Netz bleibt sie
 * nahe null; waechst sie, staut sich das Netz hinter diesem
 * Knoten.
 */
#if WORKLOAD_MODE

static volatile uint32_t wl_rep_seq;
static volatile uint16_t wl_rep_slot;
static volatile uint16_t wl_rep_pass;
static volatile uint32_t wl_rep_rx;
static volatile uint32_t wl_rep_gaps;
static volatile int32_t  wl_rep_first;
static volatile uint32_t wl_rep_answered;
static volatile uint32_t wl_rep_dropped;
static volatile uint32_t wl_rep_open;
static volatile uint32_t wl_rep_wait_sum;
static volatile uint32_t wl_rep_wait_max;
static volatile uint32_t wl_rep_queue_max;
static volatile uint32_t wl_rep_stray;
static volatile uint32_t wl_rep_stray_req;   /* Bitmaske: fremde Ziele */
static volatile int32_t  wl_rep_first_err;   /* us ab Slotbeginn, -1 = keiner */

/*
 * Momentaufnahmen fuer die Fehlersuche: das rohe Wort des ersten
 * fremden Pakets, die Programmzaehler aller State-Machines in dem
 * Augenblick -- und noch einmal am Slotende, wenn das Netz eigentlich
 * leer ist. Steht dort eine Eingangsstufe mitten im Paket (PC 5), hat
 * sie einen Strobe verloren und wartet auf einen, der nie kommt.
 */
static volatile uint32_t wl_rep_word;
static volatile uint32_t wl_rep_pc_err;
static volatile uint32_t wl_rep_pc_end;

static void wl_core1(void)
{
    uint32_t seen = 0;
    char hier[8];

    bench_addr_str(NODE_ADDRESS, hier);

    while (true) {
        const uint32_t s = wl_rep_seq;

        if (s != seen) {
            seen = s;

            const uint slot = wl_rep_slot;
            const uint32_t a = wl_rep_answered;

            printf("WLNODE slot=%u durchlauf=%u knoten=%s route=%s "
                   "angebot=%lu anfragen=%lu luecken=%lu erste=%ld "
                   "antworten=%lu verworfen=%lu offen=%lu "
                   "warte_mittel=%lu warte_max=%lu schlange_max=%lu "
                   "fremd=%lu fremde_ziele=%04lx erster_fehler_us=%ld "
                   "wort=%08lx pc_fehler=%08lx pc_ende=%08lx\n",
                   slot, (unsigned) wl_rep_pass, hier,
                   wl_strategy_name(wl_strategy(slot)),
                   (unsigned long) wl_rate[wl_level(slot)],
                   (unsigned long) wl_rep_rx,
                   (unsigned long) wl_rep_gaps,
                   (long) wl_rep_first,
                   (unsigned long) a,
                   (unsigned long) wl_rep_dropped,
                   (unsigned long) wl_rep_open,
                   (unsigned long) (a ? wl_rep_wait_sum / a : 0u),
                   (unsigned long) wl_rep_wait_max,
                   (unsigned long) wl_rep_queue_max,
                   (unsigned long) wl_rep_stray,
                   (unsigned long) wl_rep_stray_req,
                   (long) wl_rep_first_err,
                   (unsigned long) wl_rep_word,
                   (unsigned long) wl_rep_pc_err,
                   (unsigned long) wl_rep_pc_end);
        }

        tight_loop_contents();
    }
}

/*
 * Vier PIO0-SMs und der Router in einem Wort, je sechs Bit:
 *   Bits 0..23   SM0..SM3, PC relativ zur Eingangsstufe (0..23);
 *                Einspeiser im eigenen Vorspann: 32 + PC
 *   Bits 24..29  Router-PC (absolut, Programm liegt bei 0)
 */
static uint32_t wl_pcs(uint input_offset, uint relay_offset)
{
    uint32_t v = 0;

    for (uint sm = 0; sm < 4; ++sm) {
        const uint pc = pio_sm_get_pc(pio0, sm);
        uint code;

        if (pc >= relay_offset &&
            pc < relay_offset + injector_program.length) {
            code = 32u + (pc - relay_offset);
        } else {
            code = (pc - input_offset) & 31u;
        }

        v |= (uint32_t) (code & 63u) << (6u * sm);
    }

    return v | ((uint32_t) (pio_sm_get_pc(pio1, 0) & 63u) << 24);
}

static void workload_run(
    uint input_offset, uint relay_offset, uint router_offset
) {
    const uint inject_sm = input_count;
    uint32_t diag_word = 0, diag_pc_err = 0;

    /* Warteschlange offener Anfragen: Faelligkeit und Nummer. */
    static uint32_t q_due[WL_QUEUE];
    static uint32_t q_seq[WL_QUEUE];
    uint q_head = 0, q_count = 0;
    uint32_t last_due = 0;

    bench_time_t now;
    int32_t  cur = -2;
    uint32_t rng = 0x9e3779b9u ^ (NODE_ADDRESS * 0x85ebca6bu);

    uint32_t resp_tpl = 0;
    uint     resp_shift = 0;

    uint32_t rx = 0, gaps = 0, lastseq = 0, answered = 0, dropped = 0;
    uint32_t wait_sum = 0, wait_max = 0, queue_max = 0, stray = 0;
    uint32_t stray_req = 0;
    int32_t  firstseq = -1;
    int32_t  first_err = -1;

    uint64_t slot_end = 0;
    uint32_t slot_begin32 = 0;

    printf("Lastbetrieb: %u Slots, Bearbeitungszeit 0..%u us, "
           "Einspeise-SM %u, Kennung %x.\n",
           (unsigned) WL_SLOTS, (unsigned) WL_DELAY_MAX_US,
           inject_sm, (unsigned) NODE_ADDRESS);

    multicore_launch_core1(wl_core1);

    while (true) {
        const uint64_t t   = time_us_64();
        const uint32_t t32 = (uint32_t) t;

        if (t >= slot_end) {
            if (cur >= 0) {
                wl_rep_slot      = (uint16_t) (cur % (int32_t) WL_SLOTS);
                wl_rep_pass      = (uint16_t) (cur / (int32_t) WL_SLOTS);
                wl_rep_rx        = rx;
                wl_rep_gaps      = gaps;
                wl_rep_first     = firstseq;
                wl_rep_answered  = answered;
                wl_rep_dropped   = dropped;
                wl_rep_open      = q_count;
                wl_rep_wait_sum  = wait_sum;
                wl_rep_wait_max  = wait_max;
                wl_rep_queue_max = queue_max;
                wl_rep_stray     = stray;
                wl_rep_stray_req = stray_req;
                wl_rep_first_err = first_err;
                wl_rep_word      = diag_word;
                wl_rep_pc_err    = diag_pc_err;
                wl_rep_pc_end    = wl_pcs(input_offset, relay_offset);
                wl_rep_seq++;
            }

            wl_now(t, &now);

            bench_rearm(input_offset, relay_offset, router_offset);

            cur = now.global;
            q_head = 0; q_count = 0; last_due = t32;
            rx = 0; gaps = 0; lastseq = 0; answered = 0; dropped = 0;
            wait_sum = 0; wait_max = 0; queue_max = 0; stray = 0;
            stray_req = 0; firstseq = -1; first_err = -1;
            diag_word = 0; diag_pc_err = 0;

            if (cur >= 0) {
                uint8_t dims[4];
                const uint k = wl_response_dims(
                    wl_strategy(now.slot), NODE_ADDRESS, dims);

                resp_tpl = wl_template(NODE_ADDRESS, dims, k, false,
                                       &resp_shift);
            }

            slot_end = bench_slot_end_us(0, now.global);
            slot_begin32 = (uint32_t) (slot_end -
                                       (uint64_t) BENCH_SLOT_MS * 1000u);
            continue;
        }

        /* 1. Anfragen abholen. */
        while (!pio_sm_is_rx_fifo_empty(pio1, 0)) {
            const uint32_t word = bench_reverse32(pio_sm_get(pio1, 0));
            const uint32_t payload = word & ((1u << PAYLOAD_BITS) - 1u);

            if (cur < 0 ||
                (payload >> 20) != (uint32_t) NODE_ADDRESS ||
                (payload & WL_KIND_REQ) == 0u) {
                stray++;
                /* Intakte Anfrage, nur fuer jemand anderen? */
                if (payload & WL_KIND_REQ) {
                    stray_req |= 1u << (payload >> 20);
                }
                if (first_err < 0) {
                    first_err   = (int32_t) (t32 - slot_begin32);
                    diag_word   = word;
                    diag_pc_err = wl_pcs(input_offset, relay_offset);
                }
                continue;
            }

            const uint32_t seq = payload & WL_SEQ_MASK;

            if (firstseq < 0) {
                firstseq = (int32_t) seq;
            } else if (seq != ((lastseq + 1u) & WL_SEQ_MASK)) {
                gaps++;
                if (first_err < 0) {
                    first_err = (int32_t) (t32 - slot_begin32);
                }
            }
            lastseq = seq;
            rx++;

            if (q_count == WL_QUEUE) {
                dropped++;
                continue;
            }

            /*
             * Faellig nach zufaelliger Bearbeitungszeit -- aber nie
             * vor der Vorgaengerin. Die Reihenfolge bleibt so
             * erhalten, und die Senke kann streng pruefen.
             */
            uint32_t due = t32 + wl_below(wl_rand(&rng),
                                          WL_DELAY_MAX_US + 1u);

            if ((int32_t) (due - last_due) < 0) {
                due = last_due;
            }
            last_due = due;

            const uint tail = (q_head + q_count) & (WL_QUEUE - 1u);

            q_due[tail] = due;
            q_seq[tail] = seq;
            q_count++;

            if (q_count > queue_max) {
                queue_max = q_count;
            }
        }

        /* 2. Faellige Antwort einspeisen. */
        if (q_count &&
            (int32_t) (t32 - q_due[q_head]) >= 0 &&
            !pio_sm_is_tx_fifo_full(pio0, inject_sm)) {

            pio_sm_put(pio0, inject_sm,
                       resp_tpl |
                       (wl_response_payload(NODE_ADDRESS, q_seq[q_head])
                        << resp_shift));

            const uint32_t w = t32 - q_due[q_head];

            wait_sum += w;
            if (w > wait_max) {
                wait_max = w;
            }

            answered++;
            q_head = (q_head + 1u) & (WL_QUEUE - 1u);
            q_count--;
        }
    }
}

#endif /* WORKLOAD_MODE */

/*
 * ============================================================
 * Knotentest -- Transitknoten
 * ============================================================
 *
 * Ist dieser Knoten der Pruefling des Slots, zaehlt er die lokal
 * zugestellten Pakete je Eingang, prueft ihre Folge und speist auf
 * Wunsch selbst ein, reihum ueber alle Ausgaenge.
 *
 * Ist er es nicht, leitet seine PIO hoechstens einen einzelnen
 * Zubringer- oder Abflussstrom weiter. Bei ihm darf dann NICHTS
 * lokal ankommen; was doch ankommt, meldet er als NTSTRAY. Damit
 * faellt auch auf, wenn der Pruefling Verkehr in die falsche
 * Richtung schickt.
 */
#if NODETEST_MODE

static volatile uint32_t nt_rep_seq;
static volatile uint16_t nt_rep_slot;
static volatile uint16_t nt_rep_pass;
static volatile bool     nt_rep_dut;
static volatile uint32_t nt_rep_rx[CUBE_DIMENSIONS];
static volatile uint32_t nt_rep_gaps[CUBE_DIMENSIONS];
static volatile int32_t  nt_rep_first[CUBE_DIMENSIONS];
static volatile uint32_t nt_rep_inj[CUBE_DIMENSIONS];
static volatile uint32_t nt_rep_inj_full;
static volatile uint32_t nt_rep_stray;
static volatile int32_t  nt_rep_first_err;
static volatile uint32_t nt_rep_word;
static volatile uint32_t nt_rep_pc_err;
static volatile uint32_t nt_rep_pc_end;

/* Programmzaehler aller SMs in einem Wort, wie im Lastbetrieb. */
static uint32_t nt_pcs(uint input_offset, uint relay_offset)
{
    uint32_t v = 0;

    for (uint sm = 0; sm < 4; ++sm) {
        const uint pc = pio_sm_get_pc(pio0, sm);
        uint code;

        if (pc >= relay_offset &&
            pc < relay_offset + injector_program.length) {
            code = 32u + (pc - relay_offset);
        } else {
            code = (pc - input_offset) & 31u;
        }

        v |= (uint32_t) (code & 63u) << (6u * sm);
    }

    return v | ((uint32_t) (pio_sm_get_pc(pio1, 0) & 63u) << 24);
}

static void nt_core1(void)
{
    uint32_t seen = 0;
    char hier[8];

    bench_addr_str(NODE_ADDRESS, hier);

    while (true) {
        const uint32_t s = nt_rep_seq;

        if (s != seen) {
            nt_cfg_t c;
            char msk[8];

            seen = s;
            nt_cfg_at(nt_rep_slot, &c);
            bench_addr_str(c.inmask, msk);

            if (nt_rep_dut) {
                printf("NTDUT slot=%u durchlauf=%u knoten=%s eingaenge=%s "
                       "lokal=%u einspeisen=%u empfangen=",
                       (unsigned) nt_rep_slot, (unsigned) nt_rep_pass,
                       hier, msk, (unsigned) c.local_pct,
                       (unsigned) c.inject);

                for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                    printf("%s%u:%lu:%lu:%ld", d ? "," : "", d,
                           (unsigned long) nt_rep_rx[d],
                           (unsigned long) nt_rep_gaps[d],
                           (long) nt_rep_first[d]);
                }

                printf(" eingespeist=");
                for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                    printf("%s%u:%lu", d ? "," : "", d,
                           (unsigned long) nt_rep_inj[d]);
                }

                printf(" einspeise_stau=%lu fremd=%lu erster_fehler_us=%ld "
                       "wort=%08lx pc_fehler=%08lx pc_ende=%08lx\n",
                       (unsigned long) nt_rep_inj_full,
                       (unsigned long) nt_rep_stray,
                       (long) nt_rep_first_err,
                       (unsigned long) nt_rep_word,
                       (unsigned long) nt_rep_pc_err,
                       (unsigned long) nt_rep_pc_end);
            } else if (nt_rep_stray) {
                char dut[8];

                bench_addr_str(c.dut, dut);
                printf("NTSTRAY slot=%u durchlauf=%u knoten=%s dut=%s n=%lu "
                       "erster_fehler_us=%ld wort=%08lx\n",
                       (unsigned) nt_rep_slot, (unsigned) nt_rep_pass,
                       hier, dut, (unsigned long) nt_rep_stray,
                       (long) nt_rep_first_err,
                       (unsigned long) nt_rep_word);
            }
        }

        tight_loop_contents();
    }
}

static void nodetest_run(
    uint input_offset, uint relay_offset, uint router_offset
) {
    const uint inject_sm = input_count;
    const uint total = nt_slots();

    nt_cfg_t cfg = { 0, 0, 0, 0 };
    bench_time_t now;
    int32_t cur = -2;
    bool    is_dut = false;

    uint32_t rx[CUBE_DIMENSIONS], gaps[CUBE_DIMENSIONS], last[CUBE_DIMENSIONS];
    int32_t  first[CUBE_DIMENSIONS];
    uint32_t inj[CUBE_DIMENSIONS], inj_seq[CUBE_DIMENSIONS];
    uint32_t inj_tpl[CUBE_DIMENSIONS];
    uint     inj_sh[CUBE_DIMENSIONS];
    uint8_t  outs[CUBE_DIMENSIONS];
    uint     nouts = 0, inj_rr = 0;
    uint32_t inj_full = 0, stray = 0;
    int32_t  first_err = -1;
    uint32_t diag_word = 0, diag_pc = 0;

    uint64_t slot_end = 0;
    uint32_t slot_begin32 = 0;

    printf("Knotentest: %u Slots, Einspeise-SM %u.\n", total, inject_sm);

    multicore_launch_core1(nt_core1);

    while (true) {
        const uint64_t t   = time_us_64();
        const uint32_t t32 = (uint32_t) t;

        if (t >= slot_end) {
            if (cur >= 0) {
                nt_rep_slot = (uint16_t) (cur % (int32_t) total);
                nt_rep_pass = (uint16_t) (cur / (int32_t) total);
                nt_rep_dut  = is_dut;
                for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                    nt_rep_rx[d]    = rx[d];
                    nt_rep_gaps[d]  = gaps[d];
                    nt_rep_first[d] = first[d];
                    nt_rep_inj[d]   = inj[d];
                }
                nt_rep_inj_full  = inj_full;
                nt_rep_stray     = stray;
                nt_rep_first_err = first_err;
                nt_rep_word      = diag_word;
                nt_rep_pc_err    = diag_pc;
                nt_rep_pc_end    = nt_pcs(input_offset, relay_offset);
                nt_rep_seq++;
            }

            nt_now(t, total, &now);
            bench_rearm(input_offset, relay_offset, router_offset);

            cur = now.global;
            for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                rx[d] = 0; gaps[d] = 0; last[d] = 0; first[d] = -1;
                inj[d] = 0; inj_seq[d] = 0;
            }
            inj_full = 0; stray = 0; first_err = -1;
            diag_word = 0; diag_pc = 0; inj_rr = 0;

            is_dut = false;

            if (cur >= 0) {
                nt_cfg_at(now.slot, &cfg);
                is_dut = (cfg.dut == (uint8_t) NODE_ADDRESS);

                if (is_dut) {
                    nouts = nt_bits(NODE_ADDRESS, false, outs);

                    for (uint o = 0; o < nouts; ++o) {
                        uint8_t eg[CUBE_DIMENSIONS];
                        const uint m = nt_egress_dims(NODE_ADDRESS,
                                                      outs[o], eg);
                        inj_tpl[o] = wl_template(NODE_ADDRESS, eg, m,
                                                 false, &inj_sh[o]);
                    }
                }
            }

            slot_end = bench_slot_end_us(0, now.global);
            slot_begin32 = (uint32_t) (slot_end -
                                       (uint64_t) BENCH_SLOT_MS * 1000u);
            continue;
        }

        while (!pio_sm_is_rx_fifo_empty(pio1, 0)) {
            const uint32_t word = bench_reverse32(pio_sm_get(pio1, 0));
            const uint32_t payload = word & ((1u << PAYLOAD_BITS) - 1u);
            const uint stream = payload >> 18;
            const uint kind = stream >> 4;
            const uint in = (stream >> 2) & 3u;

            if (!is_dut || kind != NT_KIND_LOCAL ||
                ((cfg.inmask >> in) & 1u) == 0u) {
                stray++;
                if (first_err < 0) {
                    first_err = (int32_t) (t32 - slot_begin32);
                    diag_word = word;
                    diag_pc   = nt_pcs(input_offset, relay_offset);
                }
                continue;
            }

            const uint32_t seq = payload & NT_SEQ_MASK;

            if (first[in] < 0) {
                first[in] = (int32_t) seq;
            } else if (seq != ((last[in] + 1u) & NT_SEQ_MASK)) {
                gaps[in]++;
                if (first_err < 0) {
                    first_err = (int32_t) (t32 - slot_begin32);
                    diag_word = word;
                    diag_pc   = nt_pcs(input_offset, relay_offset);
                }
            }

            last[in] = seq;
            rx[in]++;
        }

        /*
         * Einspeisen nur im Sendefenster, damit am Slotende nichts
         * mehr unterwegs ist, wenn alle neu aufsetzen.
         */
        if (is_dut && cfg.inject &&
            (t32 - slot_begin32) >= BENCH_START_MS * 1000u &&
            (t32 - slot_begin32) < (BENCH_START_MS + BENCH_SEND_MS) * 1000u) {

            if (pio_sm_is_tx_fifo_full(pio0, inject_sm)) {
                inj_full++;
            } else {
                const uint o = inj_rr;
                const uint d = outs[o];
                const uint stream = nt_stream(NT_KIND_INJECT, 0u, d);

                inj_rr = (o + 1u == nouts) ? 0u : o + 1u;

                pio_sm_put(pio0, inject_sm,
                           inj_tpl[o] |
                           (nt_payload(stream, inj_seq[d]) << inj_sh[o]));
                inj_seq[d]++;
                inj[d]++;
            }
        }
    }
}

#endif /* NODETEST_MODE */

int main(void)
{
    stdio_init_all();

    derive_topology();
    wait_for_console();

    printf("\n");
    printf("PIO cube transit (Knoten %u%u%u%u)\n",
           (NODE_ADDRESS >> 3) & 1u, (NODE_ADDRESS >> 2) & 1u,
           (NODE_ADDRESS >> 1) & 1u, NODE_ADDRESS & 1u);
    printf("=============================\n");
    printf("%u Eingaenge, %u Ausgaenge, Paket %u Bit\n",
           input_count, output_count, (unsigned) LINK_BITS);

    printf("Token dieses Knotens:\n");
    for (uint t = 0; t < output_count; ++t) {
        printf("  %u -> D%u  (SELECT=%u, READY=%u)\n",
               t, output_dim[t],
               PIN_SEL_BASE + t, LINK_READY(output_dim[t]));
    }
    printf("  %u -> LOCAL\n", output_count);

    printf("Eingaenge:\n");
    for (uint i = 0; i < input_count; ++i) {
        const uint d = input_dim[i];
        printf("  D%u: DATA=%2u STROBE=%2u SELECT=%2u READY=%2u\n",
               d, LINK_DATA(d), LINK_STROBE(d),
               LINK_SELECT(d), LINK_READY(d));
    }
    printf("Ausgang gemeinsam: DATA=%u STROBE=%u\n",
           PIN_OUT_DATA, PIN_OUT_STROBE);

    /* Eingangspins definiert auf Eingang mit Pulldown. */
    for (uint i = 0; i < input_count; ++i) {
        const uint base = LINK_DATA(input_dim[i]);

        for (uint j = 0; j < 3; ++j) {
            gpio_init(base + j);
            gpio_set_dir(base + j, GPIO_IN);
            gpio_set_pulls(base + j, false, true);
        }
    }

    for (uint i = 0; i < output_count; ++i) {
        const uint pin = LINK_READY(output_dim[i]);

        gpio_init(pin);
        gpio_set_dir(pin, GPIO_IN);
        gpio_set_pulls(pin, false, true);
    }

    /* PIO1: Router mit gepatchtem Programm. */
    const uint router_offset = load_router(pio1);
    init_router(pio1, 0, router_offset);

    /* PIO0: Eingangsstufen plus Einspeiser. */
    const uint input_offset =
        pio_add_program(pio0, &input_stage_program);

    for (uint i = 0; i < input_count; ++i) {
        init_input_stage(pio0, i, input_offset, input_dim[i]);
    }

    /*
     * Die freien Ring-Plaetze bekommen ebenfalls den Einspeiser.
     * Ungefuettert verhaelt er sich exakt wie ein reiner
     * Token-Weiterreicher -- ein eigenes Programm dafuer braucht es
     * deshalb nicht mehr.
     */
    const uint relay_offset = load_injector(pio0, input_offset);

    for (uint sm = input_count; sm < 4; ++sm) {
        init_injector(pio0, sm, relay_offset, input_offset);
    }

    /*
     * Token in den Ring geben, BEVOR die SMs laufen. Genau ein Flag
     * darf gesetzt sein -- das ist die Exklusivitaet, die ein
     * einzelnes IRQ-Flag als Mutex nicht liefern kann.
     */
    pio_sm_exec(pio0, 0, pio_encode_irq_set(false, TOKEN_IRQ));

    for (uint sm = 0; sm < 4; ++sm) {
        pio_sm_set_enabled(pio0, sm, true);
    }

    printf("Bereit.\n");

    /* Kehrt nie zurueck. */
#if NODETEST_MODE
    nodetest_run(input_offset, relay_offset, router_offset);
#elif WORKLOAD_MODE
    workload_run(input_offset, relay_offset, router_offset);
#else
    bench_run(input_offset, relay_offset, router_offset);
#endif
}
