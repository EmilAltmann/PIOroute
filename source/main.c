#include <stdio.h>
#include <stdint.h>

#include "pico/stdlib.h"
#include "pico/stdio_usb.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "pico/multicore.h"

#include "link_tx.pio.h"
#include "link_config.h"
#include "packet.h"
#include "bench.h"
#include "workload.h"
#include "nodetest.h"

#include <math.h>

#ifndef WORKLOAD_MODE
#define WORKLOAD_MODE 0
#endif
#ifndef NODETEST_MODE
#define NODETEST_MODE 0
#endif

/*
 * Quellknoten, Adresse 0000.
 *
 * Kein Eingang, vier Ausgaenge. Damit gibt es keine geteilte
 * Ressource -- und folglich auch keine Arbitrierung, keinen
 * Token-Ring und keinen internen Link. Der Knoten besteht schlicht
 * aus vier unabhaengigen Sende-State-Machines, die alle dasselbe
 * Programm ausfuehren und sich nur in ihren Pin-Basen
 * unterscheiden.
 *
 * Anders als eine Transitstufe teilt die Quelle DATA und STROBE
 * NICHT ueber ihre Ausgaenge. Der Grund ist Bequemlichkeit, nicht
 * Notwendigkeit: Ohne Teilung braucht es keine gemeinsame
 * Bitschleife und damit keine Instruktionsakrobatik. Aus Sicht des
 * Nachbarn sieht der Link identisch aus.
 *
 * Die CPU verbraucht das erste Routing-Token selbst -- sie
 * berechnet die Route ohnehin -- und schiebt den Rest in die FIFO
 * der gewaehlten State-Machine.
 */

/*
 * Alle Links fuehren die volle Paketlaenge. Die Quelle verbraucht
 * Token 0 und schiebt das Wort um TOKEN_BITS nach rechts -- die
 * beiden Fuellbits entstehen dabei von selbst, weil in C oben
 * Nullen nachruecken. Die Auffuellung, die einen Transitknoten
 * Instruktionen kostet, ist hier gratis.
 */
#define TX_BITS LINK_BITS

/*
 * ============================================================
 * Wuerfel-Reset ueber eine geteilte RUN-Leitung
 * ============================================================
 *
 * Alle Knoten haengen mit RUN an einer Leitung, die dieser Pin
 * herunterzieht. Zwei Dinge sind dabei wichtig:
 *
 * OPEN DRAIN. Der Ausgangswert bleibt immer 0; geschaltet wird nur
 * die RICHTUNG. Als Eingang ist der Pin hochohmig und die internen
 * Pull-ups der Knoten ziehen RUN hoch. Wuerde die Quelle aktiv high
 * treiben, kaempfte sie gegen einen gleichzeitig gedrueckten
 * Taster -- und gegen fuenfzehn Boards, die gerade im Reset sind.
 *
 * DIE QUELLE HAENGT NICHT MIT DRAN. Sonst wuerde sie sich selbst
 * zuruecksetzen und die Leitung dabei sofort loslassen; der Impuls
 * waere nur Mikrosekunden lang. So haelt sie ihn kontrolliert und
 * setzt ihren eigenen Zustand danach in Software zurueck.
 */
#define PIN_CUBE_RESET   22u
#define RESET_PULSE_MS   20u

static void cube_reset_init(void)
{
    gpio_init(PIN_CUBE_RESET);
    gpio_put(PIN_CUBE_RESET, 0);        /* Wert steht fest auf low */
    gpio_set_dir(PIN_CUBE_RESET, GPIO_IN);   /* losgelassen */
}

static void wait_for_console(void)
{
    const absolute_time_t deadline = make_timeout_time_ms(8000);

    while (!stdio_usb_connected() &&
           absolute_time_diff_us(get_absolute_time(), deadline) > 0) {
        sleep_ms(50);
    }

    sleep_ms(600);
}

/*
 * Eine Sende-SM fuer Dimension d. Alle Aufrufe laden dasselbe
 * Programm.
 */
static void init_tx(PIO pio, uint sm, uint offset, uint dim)
{
    const uint pin_data   = LINK_DATA(dim);
    const uint pin_strobe = LINK_STROBE(dim);
    const uint pin_ready  = LINK_READY(dim);

    pio_sm_config config =
        link_tx_program_get_default_config(offset);

    sm_config_set_out_pins(&config, pin_data, 1);

    /* Side-Set = STROBE (Bit 0) und SELECT (Bit 1). */
    sm_config_set_sideset_pins(&config, pin_strobe);

    /* IN-Basis = eigenes READY, damit WAIT ... PIN 0 passt. */
    sm_config_set_in_pins(&config, pin_ready);

    sm_config_set_out_shift(&config, true, true, 32);
    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    /* DATA, STROBE und SELECT treiben wir. */
    pio_gpio_init(pio, pin_data);
    pio_gpio_init(pio, pin_strobe);
    pio_gpio_init(pio, LINK_SELECT(dim));

    pio_sm_set_consecutive_pindirs(pio, sm, pin_data, 3, true);
    pio_sm_set_consecutive_pindirs(pio, sm, pin_ready, 1, false);

    /* READY kommt vom Nachbarn; ohne Nachbar heisst das "nicht
     * bereit", nicht "floatend". */
    gpio_set_pulls(pin_ready, false, true);

    pio_sm_set_pins_with_mask(
        pio, sm, 0,
        (1u << pin_data) | (3u << pin_strobe)
    );

    pio_sm_init(pio, sm, offset, &config);
    pio_sm_set_enabled(pio, sm, true);
}


/*
 * ============================================================
 * Einzelpfad-Benchmark -- Quellseite
 * ============================================================
 *
 * Die Quelle ist Sender in 64 der 152 Slots: alle Pfade, die in
 * 0000 beginnen. In den uebrigen 88 schweigt sie.
 *
 * Sie hat zusaetzlich eine Aufgabe, die sonst niemand uebernehmen
 * kann: Sie gibt den Zeitnullpunkt. Mit dem Loslassen der
 * RUN-Leitung starten die Uhren aller fuenfzehn Knoten, und ab da
 * rechnet jeder denselben Zeitplan aus -- ohne Steuerkanal.
 */

static volatile uint32_t bench_rep_seq;
static volatile uint16_t bench_rep_slot;
static volatile uint16_t bench_rep_pass;
static volatile uint32_t bench_rep_sent;
static volatile uint32_t bench_rep_full;
static volatile uint32_t bench_rep_loops;
static volatile bool     bench_restart_req;

/*
 * Zaehlt die Resets. Kern 1 setzt daraufhin eine Marke ins
 * Protokoll -- und die braucht die Auswertung zwingend: Vor dem
 * Reset laufen die Uhren der Boards NICHT synchron, weil jedes
 * zuletzt zu einem anderen Zeitpunkt gestartet ist. Zeilen von
 * davor tragen deshalb Slotnummern, die nichts miteinander zu tun
 * haben. Die Knoten melden sich nach dem Reset ohnehin neu; nur
 * die Quelle startet nicht mit durch und braucht diese Marke.
 */
static volatile uint32_t bench_reset_count;

/*
 * Kern 1 berichtet und liest die Konsole.
 *
 * Kern 0 fasst stdio NICHT an -- weder printf noch getchar. Beide
 * nehmen im SDK Schloesser, und ein Kern, der in der Sendeschleife
 * auf ein Schloss laeuft, verliert genau das Messfenster, das er
 * gerade misst.
 */
static void bench_core1(void)
{
    uint32_t seen = 0;
    uint32_t seen_reset = 0;

    while (true) {
        const uint32_t r = bench_reset_count;

        if (r != seen_reset) {
            seen_reset = r;
            printf("=== Einzelpfad-Benchmark neu gestartet "
                   "(Reset %lu) ===\n", (unsigned long) r);
        }

        const uint32_t s = bench_rep_seq;

        if (s != seen) {
            bench_path_t p;
            char weg[32], von[8], nach[8];

            seen = s;

            bench_path_at(bench_rep_slot, &p);
            bench_path_str(&p, weg);
            bench_addr_str(p.start, von);
            bench_addr_str(p.target, nach);

            printf("BENCHTX slot=%u durchlauf=%u von=%s nach=%s "
                   "weg=%s hops=%u gesendet=%lu stau=%lu takte=%lu\n",
                   (unsigned) bench_rep_slot, (unsigned) bench_rep_pass,
                   von, nach, weg, (unsigned) p.hops,
                   (unsigned long) bench_rep_sent,
                   (unsigned long) bench_rep_full,
                   (unsigned long) bench_rep_loops);
        }

        const int cmd = getchar_timeout_us(0);

        if (cmd == 'r' || cmd == 'R') {
            bench_restart_req = true;
        }

        tight_loop_contents();
    }
}

/*
 * Die vier Sende-SMs neu aufsetzen.
 *
 * Laeuft in der Ruhephase am Slotanfang, wenn im ganzen Netz
 * nichts unterwegs ist. Genau deshalb ist es gefahrlos: Der
 * abgeschaltete Sende-Watchdog war gefaehrlich, WEIL er mitten im
 * Paket zuschlug.
 */
static void bench_rearm(PIO pio, uint offset)
{
    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, false);
        pio_sm_clear_fifos(pio, d);
        pio_sm_restart(pio, d);

        pio_sm_set_pins_with_mask(
            pio, d, 0,
            (1u << LINK_DATA(d)) | (3u << LINK_STROBE(d))
        );

        pio_sm_exec(pio, d, pio_encode_jmp(offset));
    }

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, true);
    }
}

/* Reset ausloesen und den Nullpunkt der Knotenuhren zurueckgeben. */
static uint64_t bench_reset_cube(PIO pio, uint offset)
{
    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, false);
        pio_sm_clear_fifos(pio, d);
    }

    gpio_set_dir(PIN_CUBE_RESET, GPIO_OUT);
    sleep_ms(RESET_PULSE_MS);
    gpio_set_dir(PIN_CUBE_RESET, GPIO_IN);

    /*
     * Ab HIER zaehlt time_us_64() auf allen Knoten. Der Versatz
     * bis dorthin -- Quarzanlauf, Boot-ROM, zweite Stufe -- ist auf
     * baugleichen Boards identisch und faellt damit heraus.
     */
    const uint64_t t0 = time_us_64();

    bench_rearm(pio, offset);

    bench_reset_count++;

    return t0;
}

static void bench_run(PIO pio, uint offset)
{
    bench_path_t path = { 0 };
    bench_time_t now;

    bool    is_tx = false;
    uint    dim   = 0;
    int32_t cur   = -2;

    uint32_t seq = 0, full = 0, loops = 0;

    printf("\n");
    printf("=== Einzelpfad-Benchmark ===\n");
    printf("%u Pfade (Selbstpruefung %u): 24 Wege Quelle->Senke "
           "und jede Knoten-zu-Knoten-Strecke.\n",
           (unsigned) BENCH_PATHS, bench_count());
    printf("Slot %u ms = %u ms Neuaufsetzen + %u ms senden + "
           "%u ms Ruhe.  Ein Durchlauf: %u s.\n",
           (unsigned) BENCH_SLOT_MS, (unsigned) BENCH_START_MS,
           (unsigned) BENCH_SEND_MS, (unsigned) BENCH_GUARD_MS,
           (unsigned) (BENCH_PATHS * BENCH_SLOT_MS / 1000u));
    printf("Vorlauf nach dem Reset: %u ms. Kennung = Adresse des "
           "Senders.\n", (unsigned) BENCH_EPOCH_MS);
    printf("'r' setzt den Wuerfel zurueck und beginnt von vorn.\n");

    cube_reset_init();

    uint64_t t0       = bench_reset_cube(pio, offset);
    uint64_t slot_end = bench_slot_end_us(t0, -1);
    uint64_t send_a   = bench_send_start_us(slot_end);
    uint64_t send_b   = bench_send_end_us(slot_end);

    multicore_launch_core1(bench_core1);

    while (true) {
        const uint64_t t = time_us_64();

        if (t >= slot_end || bench_restart_req) {
            if (bench_restart_req) {
                bench_restart_req = false;
                t0  = bench_reset_cube(pio, offset);
                cur = -2;
            }

            /* Ergebnis des abgelaufenen Slots veroeffentlichen. */
            if (cur >= 0 && is_tx) {
                bench_rep_slot  = (uint16_t) (cur % (int32_t) BENCH_PATHS);
                bench_rep_pass  = (uint16_t) (cur / (int32_t) BENCH_PATHS);
                bench_rep_sent  = seq;
                bench_rep_full  = full;
                bench_rep_loops = loops;
                bench_rep_seq++;
            }

            bench_now(time_us_64() - t0, &now);

            bench_rearm(pio, offset);

            cur   = now.global;
            seq   = 0;
            full  = 0;
            loops = 0;

            is_tx = (now.global >= 0) &&
                    bench_path_at(now.slot, &path) &&
                    (path.start == 0u);

            dim = is_tx ? path.dim[0] : 0u;

            slot_end = bench_slot_end_us(t0, now.global);
            send_a   = bench_send_start_us(slot_end);
            send_b   = bench_send_end_us(slot_end);

            continue;
        }

        if (!is_tx || t < send_a || t >= send_b) {
            continue;
        }

        loops++;

        /*
         * Ein Paket braucht zwei FIFO-Plaetze. Ist keiner frei,
         * ist der LINK der Engpass -- genau das soll er sein.
         * Bleibt stau bei null, hat stattdessen die CPU nicht
         * nachgeliefert, und die gemessene Rate ist nicht die des
         * Netzes. Deshalb steht der Wert im Bericht.
         */
        if (pio_sm_get_tx_fifo_level(pio, dim) > 2) {
            full++;
            continue;
        }

        pio_sm_put(pio, dim, TX_BITS - 1u);
        pio_sm_put(pio, dim,
                   bench_build(&path, bench_payload(0u, seq)) >> TOKEN_BITS);
        seq++;
    }
}


/*
 * ============================================================
 * Lastbetrieb -- Quelle als Client
 * ============================================================
 *
 * Erzeugt Anfragen an zufaellig gewaehlte Transitknoten, mit
 * Poisson-verteilten Abstaenden um die Angebotslast des Slots.
 *
 * Ist die Sende-FIFO des noetigen Links voll, wartet die Quelle --
 * auch mit allen folgenden Anfragen. Das ist Absicht: Ein Client,
 * der an einem verstopften Server haengt, bremst. Die Differenz
 * zwischen angebotener und tatsaechlich gesendeter Rate ist damit
 * selbst ein Messwert.
 */
#if WORKLOAD_MODE

static volatile uint32_t wl_rep_seq;
static volatile uint16_t wl_rep_slot;
static volatile uint16_t wl_rep_pass;
static volatile uint32_t wl_rep_sent;
static volatile uint32_t wl_rep_full;
static volatile uint32_t wl_rep_late_us;
static volatile uint32_t wl_rep_target[16];

static void wl_core1(void)
{
    uint32_t seen = 0;
    uint32_t seen_reset = 0;

    while (true) {
        const uint32_t r = bench_reset_count;

        if (r != seen_reset) {
            seen_reset = r;
            printf("=== Lastbetrieb neu gestartet (Reset %lu) ===\n",
                   (unsigned long) r);
        }

        const uint32_t s = wl_rep_seq;

        if (s != seen) {
            seen = s;

            const uint slot = wl_rep_slot;

            printf("WLTX slot=%u durchlauf=%u rot=%u ziele_maske=%04x route=%s angebot=%lu "
                   "gesendet=%lu stau=%lu rueckstand_us=%lu ziele=",
                   slot, (unsigned) wl_rep_pass, (unsigned) WL_ROT,
                   (unsigned) WL_TARGET_MASK,
                   wl_strategy_name(wl_strategy(slot)),
                   (unsigned long) wl_rate[wl_level(slot)],
                   (unsigned long) wl_rep_sent,
                   (unsigned long) wl_rep_full,
                   (unsigned long) wl_rep_late_us);

            for (uint x = 1; x < 15u; ++x) {
                printf("%s%lu", x > 1u ? "," : "",
                       (unsigned long) wl_rep_target[x]);
            }
            printf("\n");
        }

        const int cmd = getchar_timeout_us(0);

        if (cmd == 'r' || cmd == 'R') {
            bench_restart_req = true;
        }

        tight_loop_contents();
    }
}

/*
 * Exponentialverteilung als Tabelle, Q8 (256 = Mittelwert 1).
 *
 * logf kostet auf dem M0+ ohne FPU einige Mikrosekunden -- bei
 * 250 000 Anfragen je Sekunde bleiben pro Anfrage vier. Einmal
 * beim Start ausgerechnet, ist es ein Tabellenzugriff.
 */
static uint16_t wl_exp_q8[256];

static void wl_init_exp(void)
{
    for (uint i = 0; i < 256u; ++i) {
        const float u = ((float) i + 0.5f) / 256.0f;
        wl_exp_q8[i] = (uint16_t) (-logf(u) * 256.0f + 0.5f);
    }
}

static void workload_run(PIO pio, uint offset)
{
    /* Je Ziel: Vorlage, Lage der Nutzlast, erster Link. */
    uint32_t tpl[16];
    uint     pshift[16];
    uint     first_dim[16];

    uint32_t seq[16];
    uint32_t per_target[16];

    bench_time_t now;
    int32_t  cur = -2;
    uint32_t rng = 0x2545f491u;

    uint32_t sent = 0, full = 0;
    uint32_t rate = 0;
    uint64_t interval_q8 = 0;
    uint64_t next_q8 = 0;
    uint64_t late_max = 0;

    bool     pending = false;
    uint     target = 1;

    /* Zugelassene Ziele (WL_TARGET_MASK). */
    uint8_t  targets[14];
    uint     ntargets = 0;

    for (uint x = 1; x < 15u; ++x) {
        if ((WL_TARGET_MASK >> x) & 1u) {
            targets[ntargets++] = (uint8_t) x;
        }
    }

    wl_init_exp();

    printf("\n");
    printf("=== Lastbetrieb: Anfrage -> Antwort ===\n");
    printf("%u Slots = %u Laststufen x %u Routingstrategien, "
           "Slot %u ms, ein Durchlauf %u s.\n",
           (unsigned) WL_SLOTS, (unsigned) WL_LEVELS,
           (unsigned) WL_STRATEGIES, (unsigned) BENCH_SLOT_MS,
           (unsigned) (WL_SLOTS * BENCH_SLOT_MS / 1000u));
    printf("Ziele %04x, nur e-cube: %u, Rotation %u.\n",
           (unsigned) WL_TARGET_MASK, (unsigned) WL_ECUBE_ONLY,
           (unsigned) WL_ROT);
    printf("Bearbeitungszeit je Knoten 0..%u us. "
           "'r' setzt den Wuerfel zurueck.\n",
           (unsigned) WL_DELAY_MAX_US);

    cube_reset_init();

    uint64_t t0       = bench_reset_cube(pio, offset);
    uint64_t slot_end = bench_slot_end_us(t0, -1);
    uint64_t send_a   = 0;
    uint64_t send_b   = 0;

    multicore_launch_core1(wl_core1);

    while (true) {
        const uint64_t t = time_us_64();

        if (t >= slot_end || bench_restart_req) {
            if (bench_restart_req) {
                bench_restart_req = false;
                t0  = bench_reset_cube(pio, offset);
                cur = -2;
            }

            if (cur >= 0) {
                wl_rep_slot    = (uint16_t) (cur % (int32_t) WL_SLOTS);
                wl_rep_pass    = (uint16_t) (cur / (int32_t) WL_SLOTS);
                wl_rep_sent    = sent;
                wl_rep_full    = full;
                wl_rep_late_us = (uint32_t) (late_max >> 8);
                for (uint x = 0; x < 16u; ++x) {
                    wl_rep_target[x] = per_target[x];
                }
                wl_rep_seq++;
            }

            wl_now(time_us_64() - t0, &now);

            bench_rearm(pio, offset);

            cur      = now.global;
            sent     = 0;
            full     = 0;
            late_max = 0;
            pending  = false;

            for (uint x = 0; x < 16u; ++x) {
                seq[x] = 0;
                per_target[x] = 0;
            }

            slot_end = bench_slot_end_us(t0, now.global);
            send_a   = bench_send_start_us(slot_end);
            send_b   = bench_send_end_us(slot_end);

            if (cur >= 0) {
                const uint strat = wl_strategy(now.slot);

                for (uint x = 1; x < 15u; ++x) {
                    uint8_t dims[4];
                    const uint k = wl_request_dims(strat, x, dims);

                    tpl[x] = wl_template(0u, dims, k, true, &pshift[x]);
                    first_dim[x] = dims[0];
                }

                rate = wl_rate[wl_level(now.slot)];
                interval_q8 = rate ? ((1000000ull << 8) / rate) : 0u;
                next_q8 = send_a << 8;
            }

            continue;
        }

        if (cur < 0 || t < send_a || t >= send_b) {
            continue;
        }

        if (!pending) {
            /* Poisson: naechster Zeitpunkt aus der Tabelle. */
            if (rate) {
                const uint64_t t_q8 = t << 8;

                if (t_q8 < next_q8) {
                    continue;
                }

                if (t_q8 - next_q8 > late_max) {
                    late_max = t_q8 - next_q8;
                }

                next_q8 += (interval_q8 *
                            wl_exp_q8[wl_rand(&rng) & 0xffu]) >> 8;
            }

            target  = targets[wl_below(wl_rand(&rng), ntargets)];
            pending = true;
        }

        const uint dim = first_dim[target];

        if (pio_sm_get_tx_fifo_level(pio, dim) > 2) {
            full++;
            continue;
        }

        const uint32_t word = tpl[target] |
            (wl_request_payload(target, seq[target]) << pshift[target]);

        pio_sm_put(pio, dim, TX_BITS - 1u);
        pio_sm_put(pio, dim, word >> TOKEN_BITS);

        seq[target]++;
        per_target[target]++;
        sent++;
        pending = false;
    }
}

#endif /* WORKLOAD_MODE */

/*
 * ============================================================
 * Knotentest -- Quelle befeuert alle Eingaenge des Pruefling
 * ============================================================
 *
 * Je aktivem Eingang ein Zubringer auf einem eigenen Quell-Link.
 * Die Schleife bedient die Zubringer reihum und blockiert nie: Ist
 * eine FIFO voll, kommt der naechste dran. So staut ein langsamer
 * Eingang die anderen nicht, und X bekommt wirklich auf allen
 * Eingaengen gleichzeitig Last.
 */
#if NODETEST_MODE

static volatile uint32_t nt_rep_seq;
static volatile uint16_t nt_rep_slot;
static volatile uint16_t nt_rep_pass;
static volatile uint32_t nt_rep_full;
static volatile uint32_t nt_rep_sent[NT_STREAMS];

static void nt_core1(void)
{
    uint32_t seen = 0, seen_reset = 0;

    while (true) {
        const uint32_t r = bench_reset_count;

        if (r != seen_reset) {
            seen_reset = r;
            printf("=== Knotentest neu gestartet (Reset %lu) ===\n",
                   (unsigned long) r);
        }

        const uint32_t s = nt_rep_seq;

        if (s != seen) {
            nt_cfg_t c;
            char dut[8], msk[8];

            seen = s;
            nt_cfg_at(nt_rep_slot, &c);
            bench_addr_str(c.dut, dut);
            bench_addr_str(c.inmask, msk);

            printf("NTTX slot=%u durchlauf=%u dut=%s eingaenge=%s "
                   "lokal=%u einspeisen=%u stau=%lu s=",
                   (unsigned) nt_rep_slot, (unsigned) nt_rep_pass,
                   dut, msk, (unsigned) c.local_pct, (unsigned) c.inject,
                   (unsigned long) nt_rep_full);

            bool first = true;
            for (uint i = 0; i < NT_STREAMS; ++i) {
                if (nt_rep_sent[i]) {
                    printf("%s%u:%lu", first ? "" : ",", i,
                           (unsigned long) nt_rep_sent[i]);
                    first = false;
                }
            }
            printf("\n");
        }

        const int cmd = getchar_timeout_us(0);

        if (cmd == 'r' || cmd == 'R') {
            bench_restart_req = true;
        }

        tight_loop_contents();
    }
}

static void nodetest_run(PIO pio, uint offset)
{
    const uint total = nt_slots();

    /* Je Zubringer (hoechstens drei). */
    uint     f_in[CUBE_DIMENSIONS];         /* Eingangsdimension bei X */
    uint     f_link[CUBE_DIMENSIONS];       /* Quell-Link */
    uint32_t f_tpl_local[CUBE_DIMENSIONS];
    uint     f_sh_local[CUBE_DIMENSIONS];
    uint32_t f_tpl_fwd[CUBE_DIMENSIONS][CUBE_DIMENSIONS];
    uint     f_acc[CUBE_DIMENSIONS];
    uint     f_rr[CUBE_DIMENSIONS];
    uint     nfeeds = 0;

    uint8_t  outs[CUBE_DIMENSIONS];
    uint     nouts = 0;
    uint     pct = 0;

    uint32_t seq[NT_STREAMS], sent[NT_STREAMS];
    uint32_t full = 0;

    bench_time_t now;
    nt_cfg_t cfg;
    int32_t  cur = -2;

    printf("\n");
    printf("=== Knotentest ===\n");
    printf("Pruefling %s, %u Slots je Durchlauf (%u s).\n",
           NT_DUT ? "fest" : "alle vierzehn nacheinander",
           total, total * BENCH_SLOT_MS / 1000u);
    printf("'r' setzt den Wuerfel zurueck.\n");

    cube_reset_init();

    uint64_t t0       = bench_reset_cube(pio, offset);
    uint64_t slot_end = bench_slot_end_us(t0, -1);
    uint64_t send_a   = 0, send_b = 0;

    multicore_launch_core1(nt_core1);

    while (true) {
        const uint64_t t = time_us_64();

        if (t >= slot_end || bench_restart_req) {
            if (bench_restart_req) {
                bench_restart_req = false;
                t0  = bench_reset_cube(pio, offset);
                cur = -2;
            }

            if (cur >= 0) {
                nt_rep_slot = (uint16_t) (cur % (int32_t) total);
                nt_rep_pass = (uint16_t) (cur / (int32_t) total);
                nt_rep_full = full;
                for (uint i = 0; i < NT_STREAMS; ++i) {
                    nt_rep_sent[i] = sent[i];
                }
                nt_rep_seq++;
            }

            nt_now(time_us_64() - t0, total, &now);
            bench_rearm(pio, offset);

            cur = now.global;
            full = 0;
            nfeeds = 0;
            for (uint i = 0; i < NT_STREAMS; ++i) {
                seq[i] = 0;
                sent[i] = 0;
            }

            if (cur >= 0) {
                nt_cfg_at(now.slot, &cfg);
                pct   = cfg.local_pct;
                nouts = nt_bits(cfg.dut, false, outs);

                for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                    if (((cfg.inmask >> d) & 1u) == 0u) {
                        continue;
                    }

                    uint8_t feed[CUBE_DIMENSIONS], all[CUBE_DIMENSIONS];
                    const uint k = nt_feed_dims(cfg.dut, d, feed);
                    uint sh;

                    f_in[nfeeds]   = d;
                    f_link[nfeeds] = feed[0];
                    f_tpl_local[nfeeds] = wl_template(0u, feed, k, true,
                                                      &f_sh_local[nfeeds]);

                    for (uint o = 0; o < nouts; ++o) {
                        uint8_t eg[CUBE_DIMENSIONS];
                        const uint m = nt_egress_dims(cfg.dut, outs[o], eg);

                        for (uint h = 0; h < k; ++h) all[h] = feed[h];
                        for (uint h = 0; h < m; ++h) all[k + h] = eg[h];

                        f_tpl_fwd[nfeeds][o] =
                            wl_template(0u, all, k + m, false, &sh);
                    }

                    f_acc[nfeeds] = 0;
                    f_rr[nfeeds]  = 0;
                    nfeeds++;
                }
            }

            slot_end = bench_slot_end_us(t0, now.global);
            send_a   = bench_send_start_us(slot_end);
            send_b   = bench_send_end_us(slot_end);
            continue;
        }

        if (cur < 0 || t < send_a || t >= send_b) {
            continue;
        }

        for (uint f = 0; f < nfeeds; ++f) {
            const uint link = f_link[f];

            if (pio_sm_get_tx_fifo_level(pio, link) > 2) {
                full++;
                continue;
            }

            /*
             * Lokalanteil gleichmaessig verteilt: Bei 50 % wechseln
             * lokal und weiter einander ab, statt in Bloecken zu
             * kommen.
             */
            uint32_t word;
            uint stream;

            f_acc[f] += pct;

            if (f_acc[f] >= 100u) {
                f_acc[f] -= 100u;
                stream = nt_stream(NT_KIND_LOCAL, f_in[f], 0u);
                word = f_tpl_local[f] |
                       (nt_payload(stream, seq[stream]) << f_sh_local[f]);
            } else {
                const uint o = f_rr[f];
                f_rr[f] = (o + 1u == nouts) ? 0u : o + 1u;
                stream = nt_stream(NT_KIND_FORWARD, f_in[f], outs[o]);
                word = f_tpl_fwd[f][o] |
                       (nt_payload(stream, seq[stream])
                        << (TOKEN_BITS * CUBE_DIMENSIONS));
            }

            pio_sm_put(pio, link, TX_BITS - 1u);
            pio_sm_put(pio, link, word >> TOKEN_BITS);

            seq[stream]++;
            sent[stream]++;
        }
    }
}

#endif /* NODETEST_MODE */

int main(void)
{
    stdio_init_all();

    wait_for_console();

    printf("\n");
    printf("PIO cube source (Knoten 0000)\n");
    printf("=============================\n");
    printf("Vier Ausgaenge, kein Eingang, keine Arbitrierung.\n");
    printf("Sendet %u Bit je Paket (Token 0 wird hier verbraucht).\n",
           (unsigned) TX_BITS);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        printf("  D%u: DATA=%2u STROBE=%2u SELECT=%2u READY=%2u\n",
               d, LINK_DATA(d), LINK_STROBE(d),
               LINK_SELECT(d), LINK_READY(d));
    }

    const uint offset = pio_add_program(pio0, &link_tx_program);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        init_tx(pio0, d, offset, d);
    }

    cube_reset_init();
    printf("Bereit. Wuerfel-Reset: 'r' auf der Konsole (RUN an GP%u).\n",
           (unsigned) PIN_CUBE_RESET);

    /* Kehrt nie zurueck. */
#if NODETEST_MODE
    nodetest_run(pio0, offset);
#elif WORKLOAD_MODE
    workload_run(pio0, offset);
#else
    bench_run(pio0, offset);
#endif
}
