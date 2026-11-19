#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/sync.h"

#include "spi_link.h"
#include "spi_master.pio.h"
#include "link_config.h"
#include "packet.h"
#include "node_hw.h"

/**
 * @file node_net_spi.c
 * @brief SPI transport of a transit node: receivers, master, and the
 *        forwarding by the CPU.
 *
 * Pins as in the PIO transport (DOCUMENTATION.md, 2): the inputs on
 * their canonical blocks, the outputs on the shared OUT_DATA (MOSI) and
 * OUT_STROBE (SCK) plus SELECT_i (CS_i). The internal-link pins 21, 22
 * and 26 stay unused inputs.
 *
 * Two ways to forward, chosen by CMake (CUBE_NET):
 *
 *   spi       polling: net_receive() goes over the receivers whenever
 *             the mode calls it
 *   spi-irq   interrupts (NET_SPI_IRQ): "RX FIFO not empty" of the
 *             receivers forwards right away, the mode only takes its
 *             local packets from a ring buffer
 *
 * Setup, rearm and diagnosis are shared.
 */

static uint slave_offset;             /**< Load address of spi_slave in SLAVE_PIO */

/** Per input: word for the master that did not fit yet (output index in bits 0-1). */
static uint32_t held[CUBE_DIMENSIONS];
static uint32_t held_mask;            /**< bit i: held[i] is waiting */
static uint rr;                       /**< input that net_receive() starts with */

#if defined(CYCLES) && CYCLES
#define COUNT(var, n) ((var) += (n))   /**< count words for the cycle accounting */
static uint32_t cnt_fwd;              /**< words forwarded since net_words_take() */
static uint32_t cnt_local;            /**< words delivered locally since then */
#else
#define COUNT(var, n) ((void) 0)       /**< no cycle accounting: count nothing */
#endif

#if defined(NET_SPI_IRQ)
/** @brief Install the interrupt handlers (spi-irq, defined below). */
static void irq_init(void);
/** @brief Empty the buffers and switch the interrupt sources on (spi-irq). */
static void irq_rearm(void);
#else
bool net_loop_full;
static uint32_t loop_word;            /**< injected packet for LOCAL (net_loop_full) */
#endif

/**
 * @brief Load the master at address 0, with the READY pin of every
 *        output patched into its WAIT.
 */
static void load_master(void)
{
    static uint16_t patched[32];

    static const uint16_t wait_at[3] = {
        spi_master_offset_out_a,
        spi_master_offset_out_b,
        spi_master_offset_out_c
    };

    for (uint i = 0; i < spi_master_program.length; ++i) {
        patched[i] = spi_master_program_instructions[i];
    }

    /* Only the lower five bits of WAIT GPIO carry the pin number. */
    for (uint i = 0; i < output_count; ++i) {
        patched[wait_at[i]] = (patched[wait_at[i]] & (uint16_t) ~0x1Fu) |
                              (uint16_t) LINK_READY(output_dim[i]);
    }

    printf("SPI master: wait GPIO per output:");
    for (uint i = 0; i < output_count; ++i) {
        printf(" T%u->D%u=GP%u", i, output_dim[i],
               (unsigned) (patched[wait_at[i]] & 0x1Fu));
    }
    printf("\n");

    pio_program_t prog = spi_master_program;
    prog.instructions = patched;
    pio_add_program_at_offset(MASTER_PIO, &prog, 0);
}

/**
 * @brief Set up and start the master SM.
 */
static void init_master(void)
{
    pio_sm_config config = spi_master_program_get_default_config(0);

    sm_config_set_out_pins(&config, PIN_OUT_DATA, 1);
    sm_config_set_set_pins(&config, PIN_SEL_BASE, 3);
    sm_config_set_sideset_pins(&config, PIN_OUT_STROBE);

    /* LSB first: OUT PC takes the output index from bits 0-1. */
    sm_config_set_out_shift(&config, true, false, 32);
    sm_config_set_clkdiv(&config, SPI_CLKDIV);

    pio_gpio_init(MASTER_PIO, PIN_OUT_DATA);
    pio_gpio_init(MASTER_PIO, PIN_OUT_STROBE);
    for (uint i = 0; i < 3; ++i) {
        pio_gpio_init(MASTER_PIO, PIN_SEL_BASE + i);
    }

    pio_sm_set_consecutive_pindirs(MASTER_PIO, 0, PIN_SEL_BASE, 3, true);
    pio_sm_set_consecutive_pindirs(MASTER_PIO, 0, PIN_OUT_STROBE, 2, true);
    pio_sm_set_pins_with_mask(MASTER_PIO, 0, 0,
                              (7u << PIN_SEL_BASE) |
                              (1u << PIN_OUT_STROBE) |
                              (1u << PIN_OUT_DATA));

    pio_sm_init(MASTER_PIO, 0, spi_master_offset_entry, &config);
    pio_sm_set_enabled(MASTER_PIO, 0, true);
}

void net_init(void)
{
    /* READY of the outputs: inputs with pull-down ("not free"). */
    for (uint i = 0; i < output_count; ++i) {
        const uint pin = LINK_READY(output_dim[i]);

        gpio_init(pin);
        gpio_set_dir(pin, GPIO_IN);
        gpio_set_pulls(pin, false, true);
    }

    load_master();
    init_master();

    slave_offset = pio_add_program(SLAVE_PIO, &spi_slave_program);
    for (uint i = 0; i < input_count; ++i) {
        spi_slave_init(SLAVE_PIO, i, slave_offset, input_dim[i]);
    }

    held_mask = 0;
    rr = 0;
#if defined(NET_SPI_IRQ)
    irq_init();
#else
    net_loop_full = false;
#endif
}

void net_rearm(void)
{
#if defined(NET_SPI_IRQ)
    /* No forwarding while the state machines start again. */
    irq_set_enabled(PIO0_IRQ_0, false);
    irq_set_enabled(PIO1_IRQ_0, false);
#endif

    for (uint i = 0; i < input_count; ++i) {
        pio_sm_set_enabled(SLAVE_PIO, i, false);
    }
    pio_sm_set_enabled(MASTER_PIO, 0, false);

    for (uint i = 0; i < input_count; ++i) {
        spi_slave_reset(SLAVE_PIO, i, slave_offset, input_dim[i]);
    }

    pio_sm_clear_fifos(MASTER_PIO, 0);
    pio_sm_restart(MASTER_PIO, 0);
    pio_sm_clkdiv_restart(MASTER_PIO, 0);
    pio_sm_set_pins_with_mask(MASTER_PIO, 0, 0,
                              (7u << PIN_SEL_BASE) |
                              (1u << PIN_OUT_STROBE) |
                              (1u << PIN_OUT_DATA));
    pio_sm_exec(MASTER_PIO, 0, pio_encode_jmp(spi_master_offset_entry));

    held_mask = 0;
    rr = 0;
#if !defined(NET_SPI_IRQ)
    net_loop_full = false;
#endif

    pio_sm_set_enabled(MASTER_PIO, 0, true);
    for (uint i = 0; i < input_count; ++i) {
        pio_sm_set_enabled(SLAVE_PIO, i, true);
    }

#if defined(NET_SPI_IRQ)
    irq_rearm();
#endif
}

#if !defined(NET_SPI_IRQ)

/*
 * Forwarding. In RAM (attribute at the declaration in node_net_spi.h),
 * like the routing of the PIO transport, which does not depend on the
 * flash cache either.
 *
 * The token sits MSB first in bits 0-1 (packet.h); token index ==
 * output index. Index >= output_count is LOCAL -- the invalid ones
 * included, as with the PIO router, so that a broken packet ends up
 * visibly at the mode.
 */
bool net_receive(uint32_t *word)
{
    if (net_loop_full) {
        *word = loop_word >> TOKEN_BITS;
        net_loop_full = false;
        return true;
    }

    for (uint n = 0; n < input_count; ++n) {
        const uint i = (rr + n < input_count) ? rr + n : rr + n - input_count;
        const uint32_t bit = 1u << i;

        if (held_mask & bit) {
            if (pio_sm_is_tx_fifo_full(MASTER_PIO, 0)) {
                continue;
            }
            pio_sm_put(MASTER_PIO, 0, held[i]);
            held_mask &= ~bit;
        }

        while (!pio_sm_is_rx_fifo_empty(SLAVE_PIO, i)) {
            const uint32_t w = pio_sm_get(SLAVE_PIO, i);
            const uint t = reverse_token(w & 3u);

            if (t >= output_count) {
                *word = w >> TOKEN_BITS;
                rr = (i + 1u < input_count) ? i + 1u : 0u;
                COUNT(cnt_local, 1u);
                return true;
            }

            const uint32_t m = (w & ~3u) | t;

            COUNT(cnt_fwd, 1u);
            if (pio_sm_is_tx_fifo_full(MASTER_PIO, 0)) {
                held[i] = m;
                held_mask |= bit;
                break;
            }
            pio_sm_put(MASTER_PIO, 0, m);
        }
    }

    return false;
}

void net_inject(uint32_t word)
{
    const uint t = reverse_token(word & 3u);

    if (t >= output_count) {
        loop_word = word;
        net_loop_full = true;
        return;
    }
    pio_sm_put(MASTER_PIO, 0, (word & ~3u) | t);
}

#else /* NET_SPI_IRQ */

/*
 * ============================================================
 * Forwarding by interrupt
 * ============================================================
 *
 * PIO0_IRQ_0 = "RX FIFO not empty" of the receivers (one source per
 * input). Its handler empties the FIFOs: LOCAL words go into the ring
 * buffer for net_receive(), all others to the master.
 *
 * If the master's FIFO is full, the word waits in held[i], the source
 * of input i is switched off -- the input is not read further, flow
 * control as with polling -- and PIO1_IRQ_0 = "TX FIFO not full" of
 * the master is switched on. Its handler hands over the held words
 * (round robin), switches their inputs on again, then a waiting
 * injected packet, and switches itself off once nothing waits.
 *
 * The same if the ring buffer is full (the mode does not fetch): the
 * word waits in held[i] as well, marked in ring_mask; net_receive()
 * moves it into the ring and switches the input on again.
 *
 * The mode's side (net_receive(), net_inject()) changes shared state
 * only with interrupts off, so both handlers and the mode never get
 * in each other's way on this single core. Both handlers in RAM.
 */

#define RING 256u                     /**< ring buffer for local packets, power of two */

static volatile uint32_t ring[RING];  /**< local packets, after our token */
static volatile uint32_t ring_head;   /**< written by the handlers (and net_inject()) */
static volatile uint32_t ring_tail;   /**< written by net_receive() */
static volatile uint32_t ring_mask;   /**< bit i: held[i] is local, waiting for room in the ring */
static volatile uint32_t blocked;     /**< bit i: source of input i switched off */
static uint32_t          inject_word; /**< injected packet waiting for the master */
volatile bool            net_inject_held;

/** @brief Handler of PIO0_IRQ_0, in RAM (defined below). */
static void rx_isr(void) __attribute__((section(".time_critical.net_rx_isr")));
/** @brief Handler of PIO1_IRQ_0, in RAM (defined below). */
static void tx_isr(void) __attribute__((section(".time_critical.net_tx_isr")));

/**
 * @brief Switch the "RX FIFO not empty" source of input i on or off.
 *
 * @param i  Input (= SM in SLAVE_PIO).
 * @param on true: on.
 */
static inline void rx_source(uint i, bool on)
{
    pio_set_irq0_source_enabled(SLAVE_PIO,
        (enum pio_interrupt_source) (pis_sm0_rx_fifo_not_empty + i), on);
    blocked = on ? (blocked & ~(1u << i)) : (blocked | (1u << i));
}

/**
 * @brief Switch the "TX FIFO not full" source of the master on or off.
 *
 * @param on true: on.
 */
static inline void tx_source(bool on)
{
    pio_set_irq0_source_enabled(MASTER_PIO, pis_sm0_tx_fifo_not_full, on);
}

/**
 * @brief Is the ring buffer full?
 *
 * @return true if no further local packet fits.
 */
static inline bool ring_full(void)
{
    return ring_head - ring_tail >= RING;
}

/**
 * @brief Handler of PIO0_IRQ_0: empty the receivers.
 */
static void rx_isr(void)
{
    uint fwd = 0, loc = 0;            /* in registers; added once at the end */

    for (uint n = 0; n < input_count; ++n) {
        const uint i = (rr + n < input_count) ? rr + n : rr + n - input_count;
        const uint32_t bit = 1u << i;

        if (blocked & bit) {
            continue;
        }

        while (!pio_sm_is_rx_fifo_empty(SLAVE_PIO, i)) {
            const uint32_t w = pio_sm_get(SLAVE_PIO, i);
            const uint t = reverse_token(w & 3u);

            if (t >= output_count) {
                loc++;
                if (ring_full()) {
                    held[i] = w >> TOKEN_BITS;
                    ring_mask |= bit;
                    rx_source(i, false);
                    break;
                }
                ring[ring_head & (RING - 1u)] = w >> TOKEN_BITS;
                ring_head = ring_head + 1u;
                continue;
            }

            const uint32_t m = (w & ~3u) | t;

            fwd++;
            if (pio_sm_is_tx_fifo_full(MASTER_PIO, 0)) {
                held[i] = m;
                held_mask |= bit;
                rx_source(i, false);
                tx_source(true);
                break;
            }
            pio_sm_put(MASTER_PIO, 0, m);
        }
    }
    rr = (rr + 1u < input_count) ? rr + 1u : 0u;
    COUNT(cnt_fwd, fwd);
    COUNT(cnt_local, loc);
    (void) fwd;
    (void) loc;
}

/**
 * @brief Handler of PIO1_IRQ_0: room in the master again.
 */
static void tx_isr(void)
{
    for (uint n = 0; n < input_count && held_mask; ++n) {
        const uint i = (rr + n < input_count) ? rr + n : rr + n - input_count;
        const uint32_t bit = 1u << i;

        if (!(held_mask & bit)) {
            continue;
        }
        if (pio_sm_is_tx_fifo_full(MASTER_PIO, 0)) {
            return;
        }
        pio_sm_put(MASTER_PIO, 0, held[i]);
        held_mask &= ~bit;
        rx_source(i, true);
    }

    if (net_inject_held) {
        if (pio_sm_is_tx_fifo_full(MASTER_PIO, 0)) {
            return;
        }
        pio_sm_put(MASTER_PIO, 0, inject_word);
        net_inject_held = false;
    }

    tx_source(false);
}

/**
 * @brief Install both handlers (once, from net_init()).
 */
static void irq_init(void)
{
    irq_set_exclusive_handler(PIO0_IRQ_0, rx_isr);
    irq_set_exclusive_handler(PIO1_IRQ_0, tx_isr);
    irq_rearm();
}

/**
 * @brief Empty buffers, all inputs on, master source off, handlers on.
 */
static void irq_rearm(void)
{
    ring_head = ring_tail = 0;
    ring_mask = 0;
    held_mask = 0;
    net_inject_held = false;
    rr = 0;

    tx_source(false);
    for (uint i = 0; i < input_count; ++i) {
        rx_source(i, true);
    }

    irq_set_enabled(PIO0_IRQ_0, true);
    irq_set_enabled(PIO1_IRQ_0, true);
}

bool net_receive(uint32_t *word)
{
    if (ring_mask) {
        /* Local words that found the ring full: in, input on again. */
        const uint32_t irq = save_and_disable_interrupts();

        for (uint i = 0; i < input_count; ++i) {
            if ((ring_mask & (1u << i)) && !ring_full()) {
                ring[ring_head & (RING - 1u)] = held[i];
                ring_head = ring_head + 1u;
                ring_mask &= ~(1u << i);
                rx_source(i, true);
            }
        }
        restore_interrupts(irq);
    }

    if (ring_tail == ring_head) {
        return false;
    }
    *word = ring[ring_tail & (RING - 1u)];
    ring_tail = ring_tail + 1u;
    return true;
}

void net_inject(uint32_t word)
{
    const uint t = reverse_token(word & 3u);
    const uint32_t irq = save_and_disable_interrupts();

    if (t >= output_count) {
        /* LOCAL: straight into the ring, as if it had arrived. */
        if (!ring_full()) {
            ring[ring_head & (RING - 1u)] = word >> TOKEN_BITS;
            ring_head = ring_head + 1u;
        }
    } else if (!pio_sm_is_tx_fifo_full(MASTER_PIO, 0)) {
        pio_sm_put(MASTER_PIO, 0, (word & ~3u) | t);
    } else {
        inject_word = (word & ~3u) | t;
        net_inject_held = true;
        tx_source(true);
    }
    restore_interrupts(irq);
}

#endif /* NET_SPI_IRQ */

#if defined(CYCLES) && CYCLES
net_words_t net_words_take(void)
{
    const uint32_t irq = save_and_disable_interrupts();
    const net_words_t w = { cnt_fwd, cnt_local };

    cnt_fwd = cnt_local = 0;
    restore_interrupts(irq);
    return w;
}
#endif

/*
 * Diagnostic word, laid out like the one of the PIO transport:
 *   bits 0..23   receivers SM0..SM3, PC relative to spi_slave (0..7)
 *   bits 24..29  master PC (absolute, the program sits at 0)
 *   bit 30       a word is held back for the master (spi-irq: or an
 *                injected one, or a local one for the ring)
 * spi_slave PCs: 0 waits for CS low, 1 idle (READY high), 2..4 confirms
 * CS, 5..9 in the middle of a packet, 10 in front of the PUSH (FIFO
 * full).
 * spi_master PCs: 3 waits for a word, 5/8/11 waits for READY of output
 * 0/1/2, 13..16 bit loop, 17 releases CS.
 */
uint32_t net_diag(void)
{
    uint32_t v = 0;

    for (uint i = 0; i < input_count; ++i) {
        v |= (uint32_t) ((pio_sm_get_pc(SLAVE_PIO, i) - slave_offset) & 63u)
             << (6u * i);
    }

    v |= (uint32_t) (pio_sm_get_pc(MASTER_PIO, 0) & 63u) << 24;

#if defined(NET_SPI_IRQ)
    const bool waiting = held_mask || ring_mask || net_inject_held;
#else
    const bool waiting = held_mask != 0u;
#endif

    return v | (waiting ? 1u << 30 : 0u);
}
