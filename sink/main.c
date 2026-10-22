#include <stdio.h>
#include <stdint.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/stdio_usb.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "link_rx.pio.h"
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
 * Senkenknoten, Adresse 1111.
 *
 * Vier Eingaenge, kein Ausgang. Jedes Paket endet hier, es gibt
 * also nichts weiterzuleiten -- und damit keine geteilte Ressource,
 * keine Arbitrierung und keinen Token-Ring. Der Knoten besteht aus
 * vier voellig unabhaengigen Empfangs-State-Machines, die alle
 * dasselbe Programm ausfuehren und jede in ihre eigene FIFO
 * schreiben. Die CPU liest reihum.
 */

static void wait_for_console(void)
{
    /*
     * Im Benchmark kurz: Slot 0 beginnt BENCH_EPOCH_MS nach dem
     * Reset, und ein Knoten, der acht Sekunden auf eine Konsole
     * wartet, die nie kommt, verpasst die ersten Slots.
     */
    const absolute_time_t deadline = make_timeout_time_ms(1200);

    while (!stdio_usb_connected() &&
           absolute_time_diff_us(get_absolute_time(), deadline) > 0) {
        sleep_ms(50);
    }

    sleep_ms(600);
}

/*
 * Eine Empfangs-SM fuer Dimension d. Alle Aufrufe laden dasselbe
 * Programm; die Bitanzahl kommt einmalig ueber die FIFO.
 */
static void init_rx(PIO pio, uint sm, uint offset, uint dim)
{
    const uint pin_data  = LINK_DATA(dim);
    const uint pin_ready = LINK_READY(dim);

    pio_sm_config config =
        link_rx_program_get_default_config(offset);

    /*
     * IN-Basis = DATA. Damit trifft "wait 1 pin 1" das STROBE und
     * "wait 1 pin 2" das SELECT dieses Links.
     */
    sm_config_set_in_pins(&config, pin_data);

    /* Side-Set = eigenes READY. */
    sm_config_set_sideset_pins(&config, pin_ready);

    /*
     * Shift-right ueber die volle Paketlaenge: das erste empfangene
     * Bit landet auf Position 0, es ist nichts zurechtzuruecken.
     */
    sm_config_set_in_shift(&config, true, false, 32);

    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    pio_gpio_init(pio, pin_ready);

    pio_sm_set_consecutive_pindirs(pio, sm, pin_data, 3, false);
    pio_sm_set_consecutive_pindirs(pio, sm, pin_ready, 1, true);

    /*
     * Pulldown auf den Eingaengen: eine unbeschaltete Leitung liest
     * als 0. Fuer SELECT heisst das "keine Anforderung", fuer
     * STROBE "kein Bit" -- die sicheren Ruhezustaende.
     */
    for (uint i = 0; i < 3; ++i) {
        gpio_set_pulls(pin_data + i, false, true);
    }

    pio_sm_set_pins_with_mask(pio, sm, 0, 1u << pin_ready);

    pio_sm_init(pio, sm, offset, &config);
    pio_sm_set_enabled(pio, sm, true);

    /* Bitanzahl setzen; das Programm liest sie einmalig nach Y. */
    pio_sm_put_blocking(pio, sm, LINK_BITS - 1);
}

/*
 * ============================================================
 * Einzelpfad-Benchmark -- Senkenseite
 * ============================================================
 *
 * Die Senke ist Ziel von 64 der 152 Pfade: 24 davon kommen von
 * der Quelle, die uebrigen 40 von einem einspeisenden
 * Transitknoten.
 *
 * Sie muss dabei etwas wissen, was ein Uebersetzungsschalter
 * bisher festlegte: WIE VIELE Token dem Paket noch vorstehen. Das
 * haengt am Startknoten -- ein bei 1101 eingespeistes Paket hat
 * nur einen Knoten passiert, ein Quellpaket vier. Aus dem Pfad
 * des Slots folgt beides, deshalb braucht es dafuer keinen
 * eigenen Schalter.
 */

static volatile uint32_t bench_rep_seq;
static volatile uint16_t bench_rep_slot;
static volatile uint16_t bench_rep_pass;
static volatile uint32_t bench_rep_rx;
static volatile uint32_t bench_rep_maxseq;
static volatile uint32_t bench_rep_gaps;
static volatile int32_t  bench_rep_first;
static volatile uint32_t bench_rep_stray;
static volatile uint32_t bench_rep_stray_mask;
static volatile uint32_t bench_rep_stray_dim;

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

            if (p.target == BENCH_SINK_ADDRESS) {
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
                printf("BENCHSTRAY slot=%u knoten=1111 weg=%s n=%lu "
                       "kennungen=%04lx eingaenge=%lx\n",
                       (unsigned) bench_rep_slot, weg,
                       (unsigned long) bench_rep_stray,
                       (unsigned long) bench_rep_stray_mask,
                       (unsigned long) bench_rep_stray_dim);
            }
        }

        tight_loop_contents();
    }
}

static void bench_rearm(PIO pio, uint offset)
{
    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, false);
        pio_sm_clear_fifos(pio, d);
        pio_sm_restart(pio, d);
        pio_sm_set_pins_with_mask(pio, d, 0, 1u << LINK_READY(d));
        pio_sm_exec(pio, d, pio_encode_jmp(offset));

        /*
         * Die Bitanzahl liest das Programm einmalig beim Start
         * nach Y. Nach dem Ruecksprung an den Anfang muss sie also
         * wieder in der FIFO liegen.
         */
        pio_sm_put(pio, d, LINK_BITS - 1u);
    }

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        pio_sm_set_enabled(pio, d, true);
    }
}

static void bench_run(PIO pio, uint offset)
{
    bench_path_t path = { 0 };
    bench_time_t now;

    bool    is_rx = false;
    uint    shift = 0;
    uint    want_dim = 0;
    int32_t cur = -2;

    uint32_t rx = 0, maxseq = 0, gaps = 0, lastseq = 0;
    uint32_t stray = 0, stray_mask = 0, stray_dim = 0;
    int32_t  firstseq = -1;
    bool     first = true;

    uint64_t slot_end = 0;

    printf("Einzelpfad-Benchmark: %u Pfade (Selbstpruefung %u), "
           "Slot %u ms. Ziel von 64 Pfaden.\n",
           (unsigned) BENCH_PATHS, bench_count(),
           (unsigned) BENCH_SLOT_MS);

    multicore_launch_core1(bench_core1);

    while (true) {
        const uint64_t t = time_us_64();
        const bool boundary = (t >= slot_end);

        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            while (!pio_sm_is_rx_fifo_empty(pio, d)) {
                const uint32_t value = pio_sm_get(pio, d);

                const uint32_t payload =
                    (value >> shift) & ((1u << PAYLOAD_BITS) - 1u);

                const uint marker = (payload >> 20) & 0xfu;

                if (!is_rx || d != want_dim || marker != path.start) {
                    stray++;
                    stray_mask |= 1u << marker;
                    stray_dim  |= 1u << d;
                    continue;
                }

                const uint32_t seq = payload & 0x0fffffu;

                if (first) {
                    firstseq = (int32_t) seq;
                } else if (seq != ((lastseq + 1u) & 0x0fffffu)) {
                    gaps++;
                }

                first   = false;
                lastseq = seq;

                if (seq > maxseq) {
                    maxseq = seq;
                }

                rx++;
            }
        }

        if (!boundary) {
            continue;
        }

        if (cur >= 0 && (is_rx || stray)) {
            bench_rep_slot   = (uint16_t) (cur % (int32_t) BENCH_PATHS);
            bench_rep_pass   = (uint16_t) (cur / (int32_t) BENCH_PATHS);
            bench_rep_rx     = rx;
            bench_rep_maxseq = maxseq;
            bench_rep_gaps   = gaps;
            bench_rep_first  = firstseq;
            bench_rep_stray  = stray;
            bench_rep_stray_mask = stray_mask;
            bench_rep_stray_dim  = stray_dim;
            bench_rep_seq++;
        }

        bench_now(t, &now);

        bench_rearm(pio, offset);

        cur = now.global;

        rx = 0; maxseq = 0; gaps = 0; lastseq = 0;
        stray = 0; stray_mask = 0; stray_dim = 0;
        firstseq = -1; first = true;

        const bool valid = (now.global >= 0) &&
                           bench_path_at(now.slot, &path);

        is_rx = valid && (path.target == BENCH_SINK_ADDRESS);

        /* Auf welchem Eingang das Paket ankommen MUSS. */
        want_dim = is_rx ? path.dim[path.hops - 1u] : 0u;
        shift    = is_rx ? bench_payload_shift(&path) : 0u;

        slot_end = bench_slot_end_us(0, now.global);
    }
}


/*
 * ============================================================
 * Lastbetrieb -- Senke als Sammler
 * ============================================================
 *
 * Nimmt die Antworten aller vierzehn Knoten entgegen, gemischt auf
 * allen vier Eingaengen. Die Kennung sagt, von wem eine Antwort
 * stammt; die Nummer ist die der urspruenglichen Anfrage. Je
 * Antwortendem muss die Folge bei null beginnen und lueckenlos
 * sein -- dann ist jede Anfrage dorthin auch angekommen und
 * beantwortet worden.
 */
#if WORKLOAD_MODE

static volatile uint32_t wl_rep_seq;
static volatile uint16_t wl_rep_slot;
static volatile uint16_t wl_rep_pass;
static volatile uint32_t wl_rep_count[16];
static volatile uint32_t wl_rep_gaps[16];
static volatile int32_t  wl_rep_first[16];
static volatile uint32_t wl_rep_input[CUBE_DIMENSIONS];
static volatile uint32_t wl_rep_stray;
static volatile uint32_t wl_rep_stray_req;
static volatile int32_t  wl_rep_first_err;

static void wl_core1(void)
{
    uint32_t seen = 0;

    while (true) {
        const uint32_t s = wl_rep_seq;

        if (s != seen) {
            seen = s;

            const uint slot = wl_rep_slot;
            uint32_t sum = 0;

            for (uint x = 1; x < 15u; ++x) {
                sum += wl_rep_count[x];
            }

            printf("WLRX slot=%u durchlauf=%u route=%s angebot=%lu "
                   "summe=%lu fremd=%lu eingaenge=%lu,%lu,%lu,%lu",
                   slot, (unsigned) wl_rep_pass,
                   wl_strategy_name(wl_strategy(slot)),
                   (unsigned long) wl_rate[wl_level(slot)],
                   (unsigned long) sum,
                   (unsigned long) wl_rep_stray,
                   (unsigned long) wl_rep_input[0],
                   (unsigned long) wl_rep_input[1],
                   (unsigned long) wl_rep_input[2],
                   (unsigned long) wl_rep_input[3]);

            printf(" antworten=");
            for (uint x = 1; x < 15u; ++x) {
                printf("%s%lu", x > 1u ? "," : "",
                       (unsigned long) wl_rep_count[x]);
            }
            printf(" luecken=");
            for (uint x = 1; x < 15u; ++x) {
                printf("%s%lu", x > 1u ? "," : "",
                       (unsigned long) wl_rep_gaps[x]);
            }
            printf(" fremde_ziele=%04lx erster_fehler_us=%ld",
                   (unsigned long) wl_rep_stray_req,
                   (long) wl_rep_first_err);
            printf(" erste=");
            for (uint x = 1; x < 15u; ++x) {
                printf("%s%ld", x > 1u ? "," : "",
                       (long) wl_rep_first[x]);
            }
            printf("\n");
        }

        tight_loop_contents();
    }
}

static void workload_run(PIO pio, uint offset)
{
    uint32_t count[16], gaps[16], last[16], input[CUBE_DIMENSIONS];
    int32_t  first[16];
    uint32_t stray = 0, stray_req = 0;
    int32_t  first_err = -1;
    uint32_t slot_begin32 = 0;

    bench_time_t now;
    int32_t  cur = -2;
    uint64_t slot_end = 0;

    for (uint x = 0; x < 16u; ++x) {
        count[x] = 0; gaps[x] = 0; last[x] = 0; first[x] = -1;
    }
    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        input[d] = 0;
    }

    printf("Lastbetrieb: %u Slots, Sammler fuer 14 Knoten.\n",
           (unsigned) WL_SLOTS);

    multicore_launch_core1(wl_core1);

    while (true) {
        const uint64_t t = time_us_64();
        const bool boundary = (t >= slot_end);

        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            while (!pio_sm_is_rx_fifo_empty(pio, d)) {
                /*
                 * Kompakte Pakete: Die Nutzlast liegt bei JEDEM
                 * Absender bei Bit 0, unabhaengig von seiner
                 * Entfernung.
                 */
                const uint32_t payload =
                    pio_sm_get(pio, d) & ((1u << PAYLOAD_BITS) - 1u);

                const uint x = (payload >> 20) & 0xfu;

                if (cur < 0 || x == 0u || x == 15u ||
                    (payload & WL_KIND_REQ)) {
                    stray++;
                    if (payload & WL_KIND_REQ) {
                        stray_req |= 1u << x;
                    }
                    if (first_err < 0) {
                        first_err = (int32_t) ((uint32_t) t - slot_begin32);
                    }
                    continue;
                }

                const uint32_t seq = payload & WL_SEQ_MASK;

                if (first[x] < 0) {
                    first[x] = (int32_t) seq;
                } else if (seq != ((last[x] + 1u) & WL_SEQ_MASK)) {
                    gaps[x]++;
                    if (first_err < 0) {
                        first_err = (int32_t) ((uint32_t) t - slot_begin32);
                    }
                }

                last[x] = seq;
                count[x]++;
                input[d]++;
            }
        }

        if (!boundary) {
            continue;
        }

        if (cur >= 0) {
            wl_rep_slot = (uint16_t) (cur % (int32_t) WL_SLOTS);
            wl_rep_pass = (uint16_t) (cur / (int32_t) WL_SLOTS);
            for (uint x = 0; x < 16u; ++x) {
                wl_rep_count[x] = count[x];
                wl_rep_gaps[x]  = gaps[x];
                wl_rep_first[x] = first[x];
            }
            for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                wl_rep_input[d] = input[d];
            }
            wl_rep_stray = stray;
            wl_rep_stray_req = stray_req;
            wl_rep_first_err = first_err;
            wl_rep_seq++;
        }

        wl_now(t, &now);

        bench_rearm(pio, offset);

        cur = now.global;

        for (uint x = 0; x < 16u; ++x) {
            count[x] = 0; gaps[x] = 0; last[x] = 0; first[x] = -1;
        }
        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            input[d] = 0;
        }
        stray = 0; stray_req = 0; first_err = -1;

        slot_end = bench_slot_end_us(0, now.global);
        slot_begin32 = (uint32_t) (slot_end -
                                   (uint64_t) BENCH_SLOT_MS * 1000u);
    }
}

#endif /* WORKLOAD_MODE */

/*
 * ============================================================
 * Knotentest -- Senke
 * ============================================================
 *
 * Fuehrt je Strom Buch: weitergeleitet (Eingang x Ausgang des
 * Pruefling) und eingespeist (je Ausgang). Ein Strom darf nur auf
 * dem Senkeneingang ankommen, auf dem sein Abflussweg endet -- alles
 * andere ist Fehlleitung und wird als fremd gezaehlt.
 */
#if NODETEST_MODE

static volatile uint32_t nt_rep_seq;
static volatile uint16_t nt_rep_slot;
static volatile uint16_t nt_rep_pass;
static volatile uint32_t nt_rep_count[NT_STREAMS];
static volatile uint32_t nt_rep_gaps[NT_STREAMS];
static volatile int32_t  nt_rep_first[NT_STREAMS];
static volatile uint64_t nt_rep_expect;
static volatile uint32_t nt_rep_stray;
static volatile int32_t  nt_rep_first_err;

static void nt_core1(void)
{
    uint32_t seen = 0;

    while (true) {
        const uint32_t s = nt_rep_seq;

        if (s != seen) {
            nt_cfg_t c;
            char dut[8], msk[8];

            seen = s;
            nt_cfg_at(nt_rep_slot, &c);
            bench_addr_str(c.dut, dut);
            bench_addr_str(c.inmask, msk);

            printf("NTRX slot=%u durchlauf=%u dut=%s eingaenge=%s "
                   "lokal=%u einspeisen=%u fremd=%lu erster_fehler_us=%ld s=",
                   (unsigned) nt_rep_slot, (unsigned) nt_rep_pass,
                   dut, msk, (unsigned) c.local_pct, (unsigned) c.inject,
                   (unsigned long) nt_rep_stray, (long) nt_rep_first_err);

            const uint64_t expect = nt_rep_expect;
            bool first = true;

            for (uint i = 0; i < NT_STREAMS; ++i) {
                if (((expect >> i) & 1u) || nt_rep_count[i]) {
                    printf("%s%u:%lu:%lu:%ld", first ? "" : ",", i,
                           (unsigned long) nt_rep_count[i],
                           (unsigned long) nt_rep_gaps[i],
                           (long) nt_rep_first[i]);
                    first = false;
                }
            }
            printf("\n");
        }

        tight_loop_contents();
    }
}

static void nodetest_run(PIO pio, uint offset)
{
    const uint total = nt_slots();

    uint32_t count[NT_STREAMS], gaps[NT_STREAMS], last[NT_STREAMS];
    int32_t  first[NT_STREAMS];
    uint8_t  arrive[NT_STREAMS];       /* erwarteter Senkeneingang */
    uint64_t expect = 0;
    uint32_t stray = 0;
    int32_t  first_err = -1;

    nt_cfg_t cfg;
    bench_time_t now;
    int32_t  cur = -2;
    uint64_t slot_end = 0;
    uint32_t slot_begin32 = 0;

    for (uint i = 0; i < NT_STREAMS; ++i) {
        count[i] = 0; gaps[i] = 0; last[i] = 0; first[i] = -1; arrive[i] = 0;
    }

    printf("Knotentest: %u Slots, Senke.\n", total);

    multicore_launch_core1(nt_core1);

    while (true) {
        const uint64_t t = time_us_64();
        const bool boundary = (t >= slot_end);

        for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
            while (!pio_sm_is_rx_fifo_empty(pio, d)) {
                const uint32_t payload =
                    pio_sm_get(pio, d) & ((1u << PAYLOAD_BITS) - 1u);
                const uint i = payload >> 18;

                if (cur < 0 || ((expect >> i) & 1u) == 0u ||
                    arrive[i] != d) {
                    stray++;
                    if (first_err < 0) {
                        first_err = (int32_t) ((uint32_t) t - slot_begin32);
                    }
                    continue;
                }

                const uint32_t seq = payload & NT_SEQ_MASK;

                if (first[i] < 0) {
                    first[i] = (int32_t) seq;
                } else if (seq != ((last[i] + 1u) & NT_SEQ_MASK)) {
                    gaps[i]++;
                    if (first_err < 0) {
                        first_err = (int32_t) ((uint32_t) t - slot_begin32);
                    }
                }

                last[i] = seq;
                count[i]++;
            }
        }

        if (!boundary) {
            continue;
        }

        if (cur >= 0) {
            nt_rep_slot = (uint16_t) (cur % (int32_t) total);
            nt_rep_pass = (uint16_t) (cur / (int32_t) total);
            for (uint i = 0; i < NT_STREAMS; ++i) {
                nt_rep_count[i] = count[i];
                nt_rep_gaps[i]  = gaps[i];
                nt_rep_first[i] = first[i];
            }
            nt_rep_expect    = expect;
            nt_rep_stray     = stray;
            nt_rep_first_err = first_err;
            nt_rep_seq++;
        }

        nt_now(t, total, &now);
        bench_rearm(pio, offset);

        cur = now.global;
        for (uint i = 0; i < NT_STREAMS; ++i) {
            count[i] = 0; gaps[i] = 0; last[i] = 0; first[i] = -1;
        }
        stray = 0; first_err = -1; expect = 0;

        if (cur >= 0) {
            uint8_t outs[CUBE_DIMENSIONS];

            nt_cfg_at(now.slot, &cfg);
            const uint m = nt_bits(cfg.dut, false, outs);

            for (uint o = 0; o < m; ++o) {
                const uint sd = nt_sink_dim(cfg.dut, outs[o]);

                /* Weitergeleitet nur, wenn nicht alles lokal bleibt. */
                if (cfg.local_pct < 100u) {
                    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
                        if ((cfg.inmask >> d) & 1u) {
                            const uint i = nt_stream(NT_KIND_FORWARD, d, outs[o]);
                            expect |= 1ull << i;
                            arrive[i] = (uint8_t) sd;
                        }
                    }
                }

                if (cfg.inject) {
                    const uint i = nt_stream(NT_KIND_INJECT, 0u, outs[o]);
                    expect |= 1ull << i;
                    arrive[i] = (uint8_t) sd;
                }
            }
        }

        slot_end = bench_slot_end_us(0, now.global);
        slot_begin32 = (uint32_t) (slot_end -
                                   (uint64_t) BENCH_SLOT_MS * 1000u);
    }
}

#endif /* NODETEST_MODE */

int main(void)
{
    stdio_init_all();

    wait_for_console();

    printf("\n");
    printf("PIO cube sink (Knoten 1111)\n");
    printf("===========================\n");
    printf("Vier Eingaenge, kein Ausgang, keine Arbitrierung.\n");

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        printf("  D%u: DATA=%2u STROBE=%2u SELECT=%2u READY=%2u\n",
               d, LINK_DATA(d), LINK_STROBE(d),
               LINK_SELECT(d), LINK_READY(d));
    }

    const uint offset = pio_add_program(pio0, &link_rx_program);

    for (uint d = 0; d < CUBE_DIMENSIONS; ++d) {
        init_rx(pio0, d, offset, d);
    }

    printf("Bereit.\n");

    /* Kehrt nie zurueck. */
#if NODETEST_MODE
    nodetest_run(pio0, offset);
#elif WORKLOAD_MODE
    workload_run(pio0, offset);
#else
    bench_run(pio0, offset);
#endif
}
