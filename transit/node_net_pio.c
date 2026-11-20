#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"

#include "input_stage.pio.h"
#include "injector.pio.h"
#include "cube_router.pio.h"
#include "link_config.h"
#include "packet.h"
#include "node_hw.h"

/**
 * @file node_net_pio.c
 * @brief PIO transport of a transit node: router, input stages,
 *        injector.
 *
 * Transit node of the directed 4D hypercube.
 *
 * ONE firmware image for all transit nodes. The node address decides
 * which dimensions are inputs and which are outputs; everything else
 * follows from that and is patched into the PIO program at run time.
 *
 *   PIO0  k input stages (shared program, token ring)
 *         plus 4-k injectors -- four SMs together; when not fed, an
 *         injector only passes the token on
 *   PIO1  the router, which also delivers locally
 *
 * ------------------------------------------------------------
 * Pin assignment
 * ------------------------------------------------------------
 *
 * Inputs use the canonical 4-pin block of their dimension (see
 * packet.h). Outputs cannot: they share DATA and STROBE so that a
 * single bit loop in the router is enough. Of their block only READY
 * remains.
 *
 *   2..17   canonical blocks per dimension
 *   18..20  SELECT per output        (SET group, contiguous)
 *   21,22   INT_DATA, INT_STROBE     (internal)
 *   26,27   INT_READY, OUT_STROBE    (side-set pair)
 *   28      OUT_DATA
 *
 * A connection along dimension d from node A to B is thus:
 *
 *   A.28          -> B.LINK_DATA(d)
 *   A.27          -> B.LINK_STROBE(d)
 *   A.SEL[i]      -> B.LINK_SELECT(d)     i = index of d among A's outputs
 *   B.LINK_READY(d) -> A.LINK_READY(d)    same pin number on both sides
 */

#define TOKEN_IRQ 0                   /**< IRQ flag that circulates as the arbitration token */

/* Where the programs are; needed by the rearm. */
static uint input_offset;             /**< load address of the input stage */
static uint relay_offset;             /**< load address of the injector */
static uint router_offset;            /**< load address of the router */

/**
 * @brief Load the router -- with patched jump table and patched READY
 *        lines.
 *
 * The four table entries and the three WAIT instructions are the only
 * things that differ between transit nodes. So the program is copied
 * and adapted here instead of compiling a separate variant for every
 * address.
 *
 * @param pio PIO block of the router.
 * @return Load address of the program.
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
     * Jump table. Token < output_count points to the matching output
     * path, the token after that to local delivery.
     *
     * ------------------------------------------------------------
     * Invalid tokens must still consume the payload
     * ------------------------------------------------------------
     *
     * The remaining entries used to point back to entry. That was
     * meant to discard the packet, but only discarded the TOKEN: the
     * other 32 bits were still on the internal link, and entry
     * promptly read two payload bits as the next token. That
     * PERMANENTLY destroyed the bit alignment of the internal link --
     * a single slipped token at power-up was enough, and from then on
     * the node misrouted everything.
     *
     * Only nodes with fewer than three outputs were affected, because
     * only they have invalid entries at all: with one output it is two
     * out of four.
     *
     * An invalid token therefore now points to local delivery. This
     * path consumes exactly the 32 bits that are still pending -- the
     * alignment is preserved, the node recovers after the next packet,
     * and the broken packet ends up visibly at the CPU instead of
     * silently in the network.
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

        /* An unconditional JMP is simply the target address. */
        patched[cube_router_offset_jump_table + t] = target;
    }

    /*
     * READY line per output path. Only the lower five bits of the
     * WAIT instruction carry the GPIO number.
     */
    for (uint i = 0; i < output_count; ++i) {
        /* +1: the path sets SELECT first, the WAIT comes after it. */
        const uint16_t addr = forward_offset[i] + 1u;

        patched[addr] = (patched[addr] & (uint16_t) ~0x1Fu) |
                        (uint16_t) LINK_READY(output_dim[i]);
    }

    /*
     * Print the patched table.
     *
     * Jump table and WAIT targets are the only things that differ
     * between nodes -- and both are created at run time. If something
     * is wrong here, you would otherwise search the wiring forever.
     */
    printf("Router jump table:");
    for (uint t = 0; t < 4; ++t) {
        printf(" [%u]=%u", t,
               (unsigned) patched[cube_router_offset_jump_table + t]);
    }
    printf("   (a=%u b=%u c=%u local=%u)\n",
           (unsigned) cube_router_offset_forward_a,
           (unsigned) cube_router_offset_forward_b,
           (unsigned) cube_router_offset_forward_c,
           (unsigned) cube_router_offset_local_deliver);

    printf("Wait GPIO per output:");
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
 * @brief Set up and start the router SM.
 *
 * @param pio    PIO block.
 * @param sm     State machine.
 * @param offset Load address from load_router().
 */
static void init_router(PIO pio, uint sm, uint offset)
{
    pio_sm_config config =
        cube_router_program_get_default_config(offset);

    /* IN base = INT_DATA, "wait 1 pin 1" hits INT_STROBE. */
    sm_config_set_in_pins(&config, PIN_INT_DATA);

    /* Side-set = INT_READY (bit 0) and OUT_STROBE (bit 1). */
    sm_config_set_sideset_pins(&config, PIN_INT_READY);

    sm_config_set_out_pins(&config, PIN_OUT_DATA, 1);

    /* SET drives the SELECT lines as a contiguous group. */
    sm_config_set_set_pins(&config, PIN_SEL_BASE, 3);

    /*
     * Shift right: after 32 bits the first bit received is at bit 0,
     * so a local packet reaches the CPU in reading order. The program
     * reads the ISR bit-reversed (mov ::isr) for the token and for
     * the bit it forwards.
     */
    sm_config_set_in_shift(&config, true, false, 32);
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
 * @brief Set up an input stage for dimension dim.
 *
 * It is only started once the token is in the ring (net_init()).
 *
 * @param pio    PIO block of the input stages.
 * @param sm     State machine = place in the token ring.
 * @param offset Load address of input_stage.
 * @param dim    Input dimension (canonical pin block).
 */
static void init_input_stage(PIO pio, uint sm, uint offset, uint dim)
{
    const uint pin_data  = LINK_DATA(dim);
    const uint pin_ready = LINK_READY(dim);

    pio_sm_config config =
        input_stage_program_get_default_config(offset);

    /* IN base = DATA; pin 1 = STROBE. */
    sm_config_set_in_pins(&config, pin_data);

    /*
     * JMP PIN checks our own SELECT.
     *
     * Not through the IN group but through our own jmp_pin
     * configuration: the stage has to be able to poll SELECT while it
     * holds the arbitration token, and that needs a jump instead of a
     * wait.
     */
    sm_config_set_jmp_pin(&config, LINK_SELECT(dim));

    /* Side-set = our own READY. */
    sm_config_set_sideset_pins(&config, pin_ready);

    /* OUT and SET point to the internal link for all stages. */
    sm_config_set_out_pins(&config, PIN_INT_DATA, 1);
    sm_config_set_set_pins(&config, PIN_INT_STROBE, 1);

    /*
     * Both directions shift right: then the first bit received sits at
     * position 0 and is fetched first again when shifting out. Only
     * this way the order is preserved -- and that only works out with
     * exactly 32 bits.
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

    /* Start only once the token is in the ring -- see net_init(). */
    pio_sm_init(pio, sm, offset, &config);
}

/**
 * @brief Load the injector.
 *
 * Its last jump points into the shared relay part of the input stage.
 * That address is only known after loading, so the instruction is
 * overwritten directly in instruction memory -- not in the source
 * array. Reason: pio_add_program relocates JMP targets automatically
 * by the load offset, which would shift a pre-patched absolute target
 * again.
 *
 * @param pio          PIO block of the input stages.
 * @param input_offset Load address of input_stage.
 * @return Load address of the injector.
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
 * @brief Set up an injector (or token passer).
 *
 * When not fed it only passes the token on; that is why all free ring
 * slots get this program.
 *
 * @param pio          PIO block of the input stages.
 * @param sm           State machine = place in the token ring.
 * @param offset       Load address of the injector.
 * @param input_offset Load address of input_stage (shared relay part).
 */
static void init_injector(
    PIO pio,
    uint sm,
    uint offset,
    uint input_offset
) {
    pio_sm_config config =
        injector_program_get_default_config(offset);

    /* Like the input stage: OUT and SET onto the internal link. */
    sm_config_set_out_pins(&config, PIN_INT_DATA, 1);
    sm_config_set_set_pins(&config, PIN_INT_STROBE, 1);
    sm_config_set_out_shift(&config, true, false, 32);

    /*
     * "Do I have work?" -- X becomes all ones as long as the TX FIFO
     * holds less than one word.
     */
    sm_config_set_mov_status(&config, STATUS_TX_LESSTHAN, 1);

    sm_config_set_sideset_pins(&config, PIN_INJECT_SIDESET);

    /*
     * After the shared relay, back into OUR OWN prologue, not into the
     * input stage.
     */
    sm_config_set_wrap(&config, offset,
                       input_offset + input_stage_program.length - 1);

    sm_config_set_clkdiv(&config, LINK_CLKDIV);

    pio_sm_init(pio, sm, offset, &config);
}

void net_init(void)
{
    /* Input pins defined as inputs with pull-down. */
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

    /* PIO1: router with patched program. */
    router_offset = load_router(pio1);
    init_router(pio1, 0, router_offset);

    /* PIO0: input stages plus injector. */
    input_offset = pio_add_program(pio0, &input_stage_program);

    for (uint i = 0; i < input_count; ++i) {
        init_input_stage(pio0, i, input_offset, input_dim[i]);
    }

    /*
     * The free ring slots get the injector too. When not fed, it
     * behaves exactly like a plain token passer -- so a separate
     * program for that is no longer needed.
     */
    relay_offset = load_injector(pio0, input_offset);

    for (uint sm = input_count; sm < 4; ++sm) {
        init_injector(pio0, sm, relay_offset, input_offset);
    }

    /*
     * Put the token into the ring BEFORE the SMs run. Exactly one flag
     * may be set -- that is the exclusivity a single IRQ flag as a
     * mutex cannot provide.
     */
    pio_sm_exec(pio0, 0, pio_encode_irq_set(false, TOKEN_IRQ));

    for (uint sm = 0; sm < 4; ++sm) {
        pio_sm_set_enabled(pio0, sm, true);
    }
}

/*
 * Rearm everything -- input stages, injector, router and the
 * arbitration token.
 *
 * This is the core of the method. Before, a node that had jammed once
 * poisoned every later measurement, and only a cube reset with three
 * seconds of startup helped. Here microseconds are enough, because
 * the slot starts with a provably empty network: the previous sender
 * has been silent for GUARD milliseconds, so nothing is in flight
 * that could be torn apart.
 *
 * So every slot is a measurement of its own. An error in slot 40 no
 * longer distorts slot 41.
 */
void net_rearm(void)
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

    /* Lines to their idle state, as at a cold start. */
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
     * Entry points. After pio_sm_set_pins_with_mask, because that
     * itself executes instructions on the SM.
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
     * Exactly ONE token in the ring.
     *
     * Clear all eight flags first: if one were left over from the last
     * round, two stages would have access to the internal link at the
     * same time -- and the ring as a mutex would be broken silently
     * instead of loudly.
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
 * PC map of the input stage -- for reading the fields pc_error and
 * pc_end in WLNODE and NTDUT (encoding see net_diag):
 *   0        waits for its own token        (idle)
 *   1        checks SELECT
 *   2, 3     passes the token on            (idle)
 *   5        in the middle of a packet, waits for a strobe
 *   12, 15   waits for the router (internal link)
 *   23       hands the token back after the relay
 *
 * When idle, all stages circle between 0 and 3 because the token
 * circulates. The router then sits at 6.
 */

/*
 * Four PIO0 SMs and the router in one word, six bits each:
 *   bits 0..23   SM0..SM3, PC relative to the input stage (0..23);
 *                injector in its own prologue: 32 + PC
 *   bits 24..29  router PC (absolute, the program sits at 0)
 */
uint32_t net_diag(void)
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

#if defined(CYCLES) && CYCLES
/*
 * The router forwards in PIO; the CPU sees only the local words, and
 * those the mode counts itself (net_receive() with a word).
 */
net_words_t net_words_take(void)
{
    return (net_words_t) { NET_WORDS_UNKNOWN, NET_WORDS_UNKNOWN };
}
#endif
