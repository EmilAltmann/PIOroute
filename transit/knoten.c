#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "input_stage.pio.h"
#include "injector.pio.h"
#include "cube_router.pio.h"
#include "link_config.h"
#include "packet.h"
#include "knoten.h"

/**
 * @file knoten.c
 * @brief Hardware-Schicht eines Transitknotens: Router, Eingangsstufen,
 *        Einspeiser.
 *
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

#define TOKEN_IRQ 0                   /**< IRQ-Flag, das als Arbitrierungs-Token umlaeuft */

uint input_dim[CUBE_DIMENSIONS];
uint output_dim[CUBE_DIMENSIONS];
uint input_count;
uint output_count;

/* Wo die Programme liegen; braucht das Neuaufsetzen. */
static uint input_offset;             /**< Ladeadresse der Eingangsstufe */
static uint relay_offset;             /**< Ladeadresse des Einspeisers */
static uint router_offset;            /**< Ladeadresse des Routers */

void knoten_topologie(void)
{
    input_count  = 0;
    output_count = 0;

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        if ((NODE_ADDRESS >> d) & 1u) {
            input_dim[input_count++] = d;
        } else {
            output_dim[output_count++] = d;
        }
    }
}

/**
 * @brief Router laden -- mit gepatchter Sprungtabelle und gepatchten
 *        READY-Leitungen.
 *
 * Die vier Tabelleneintraege und die drei WAIT-Instruktionen sind
 * das Einzige, was sich zwischen Transitknoten unterscheidet.
 * Deshalb wird das Programm hier kopiert und angepasst, statt fuer
 * jede Adresse eine eigene Variante zu uebersetzen.
 *
 * @param pio PIO-Block des Routers.
 * @return Ladeadresse des Programms.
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

/**
 * @brief Router-SM einrichten und starten.
 *
 * @param pio    PIO-Block.
 * @param sm     State-Machine.
 * @param offset Ladeadresse aus load_router().
 */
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

/**
 * @brief Eine Eingangsstufe fuer Dimension dim einrichten.
 *
 * Gestartet wird sie erst, wenn der Token im Ring liegt (knoten_init()).
 *
 * @param pio    PIO-Block der Eingangsstufen.
 * @param sm     State-Machine = Platz im Token-Ring.
 * @param offset Ladeadresse von input_stage.
 * @param dim    Eingangsdimension (kanonischer Pinblock).
 */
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

/**
 * @brief Einspeiser laden.
 *
 * Sein letzter Sprung zeigt in den gemeinsamen Relay-Teil der
 * Eingangsstufe. Dessen Adresse steht erst nach dem Laden fest,
 * deshalb wird die Instruktion direkt im Instruktionsspeicher
 * ueberschrieben -- nicht im Quellarray. Grund: pio_add_program
 * relociert JMP-Ziele automatisch um den Ladeoffset, was ein
 * vorab gepatchtes absolutes Ziel wieder verschieben wuerde.
 *
 * @param pio          PIO-Block der Eingangsstufen.
 * @param input_offset Ladeadresse von input_stage.
 * @return Ladeadresse des Einspeisers.
 */
static uint load_injector(PIO pio, uint input_offset)
{
    const uint offset = pio_add_program(pio, &injector_program);

    pio->instr_mem[offset + injector_program.length - 1] =
        pio_encode_jmp(input_offset +
                       input_stage_offset_relay_prologue);

    return offset;
}

/**
 * @brief Einen Einspeiser (bzw. Token-Weiterreicher) einrichten.
 *
 * Ungefuettert reicht er nur den Token weiter; deshalb bekommen alle
 * freien Ring-Plaetze dieses Programm.
 *
 * @param pio          PIO-Block der Eingangsstufen.
 * @param sm           State-Machine = Platz im Token-Ring.
 * @param offset       Ladeadresse des Einspeisers.
 * @param input_offset Ladeadresse von input_stage (gemeinsamer Relay-Teil).
 */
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

void knoten_init(void)
{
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
    router_offset = load_router(pio1);
    init_router(pio1, 0, router_offset);

    /* PIO0: Eingangsstufen plus Einspeiser. */
    input_offset = pio_add_program(pio0, &input_stage_program);

    for (uint i = 0; i < input_count; ++i) {
        init_input_stage(pio0, i, input_offset, input_dim[i]);
    }

    /*
     * Die freien Ring-Plaetze bekommen ebenfalls den Einspeiser.
     * Ungefuettert verhaelt er sich exakt wie ein reiner
     * Token-Weiterreicher -- ein eigenes Programm dafuer braucht es
     * deshalb nicht mehr.
     */
    relay_offset = load_injector(pio0, input_offset);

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
void knoten_rearm(void)
{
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
 * Vier PIO0-SMs und der Router in einem Wort, je sechs Bit:
 *   Bits 0..23   SM0..SM3, PC relativ zur Eingangsstufe (0..23);
 *                Einspeiser im eigenen Vorspann: 32 + PC
 *   Bits 24..29  Router-PC (absolut, Programm liegt bei 0)
 */
uint32_t knoten_pcs(void)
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
