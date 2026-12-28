/*
 * arm_elf_mote — boot policy, Cooja-style execute tick, and radio
 * endpoint ops for the ARM emulated-ELF mote kind (CC2538 /
 * zoul-firefly / nRF52840 / nRF54L15; Phase 4, M22 —
 * docs/design/refactor-plan.md §3.17).
 *
 * Bodies are character-identical moves of the former runner code
 * (test/test_mixed_multinode.c init_arm_node / tick_one_arm /
 * arm_radio_ops / arm54l_radio_ops), with the enumerated seam
 * substitutions: runner callbacks → env members, `verbose` →
 * *env->verbose, nodes[idx] → the node pointer.
 *
 * The arm_mote_ops adapter table (execute/serial_input/...) stays in
 * the runner: it is entangled with emu_rx_queue_drain (frame-delivery
 * policy → Phase 5), ticking_node_idx (→ Phase 5), and the GDB stubs
 * (→ Phase 6 service).  Per §3.17 those follow their dependencies.
 */
#include "mote_impl.h"

#include "arm_elf.h"
#include "cc2538_soc.h"
#include "arm_nvic.h"       /* SCR.SLEEPDEEP for the CC2538 power mode */
#include "cc2538_uart.h"    /* arm_mote_serial_input (M38) */
#include "nrf52840_soc.h"
#include "nrf54l15_soc.h"
#include "cc13x2_soc.h"
#include "cc2650_soc.h"
#include "gdb_stub.h"       /* arm_mote_execute cpu->gdb_stub poll (M38) */
#include "sim_state.h"      /* SIM_RADIO_* for arm_elf_mote_rf_sim_state (M61) */

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Idle-loop skipping: bring the CPU up to date and drop the proof before
 * an outside input (defined with the execute tick below). */
static inline void arm_idle_touch(mixed_node_t *node);
static void arm_air_edge_rearm(mixed_node_t *node);
static void arm_air_edge_cb(void *user, cpu_event_t *ev);
static void arm_cc_channel_change(void *user, int channel);
static void nrf_radio_state_observer(void *user, uint32_t state, bool receiving);

/* ============================================================
 * Boot policy
 * ============================================================ */

/* Exact state streams for the energest plugin (first built as agent-sim
 * M4), stamped from the core's state clock (arm_node_state_ns below) and
 * inert unless power-state tracking is on.  The cc2538 keeps its own
 * rfcore_state_change path (byte-identical UI timeline); the Nordic radios
 * report through the chip-neutral hook. */
/* The nRF52840 RADIO's state as a sim_radio_state_t (#102): DISABLED is
 * off; ramping up, ready, listening and ramping down from RX are on
 * (listening); RX with a frame past its SFD is receiving; every TX state
 * (ramp-up, idle, sending, ramp-down) is transmitting -- the classes
 * arm_elf_mote_rf_sim_state gives the CC2538's states. */
static int nrf52_sim_state(uint32_t state, bool receiving) {
    switch (state) {
    case NRF_RADIO_STATE_DISABLED:  return SIM_RADIO_OFF;
    case NRF_RADIO_STATE_RXRU:
    case NRF_RADIO_STATE_RXIDLE:
    case NRF_RADIO_STATE_RXDISABLE: return SIM_RADIO_ON;
    case NRF_RADIO_STATE_RX:        return receiving ? SIM_RADIO_RX : SIM_RADIO_ON;
    default:                        return SIM_RADIO_TX;
    }
}
/* The nRF54L15's RADIO.STATE says RX while the receiver is enabled and
 * listening (TASKS_START in RXIDLE), not only while a frame is coming in,
 * so RX is "on" here and the nRF54L15 reports no "rx": its model does not
 * tell listening from receiving (the nRF52840's does, above). */
static int nrf54l_sim_state(int s) {
    switch (s) {
    case NRF54L_RADIO_STATE_RX:
    case NRF54L_RADIO_STATE_RXRU:
    case NRF54L_RADIO_STATE_RXIDLE:    return SIM_RADIO_ON;
    case NRF54L_RADIO_STATE_TXRU:
    case NRF54L_RADIO_STATE_TXIDLE:
    case NRF54L_RADIO_STATE_TX:        return SIM_RADIO_TX;
    default:                           return SIM_RADIO_OFF;
    }
}
/* The state clock: the simulated time the core's current cycle stands for,
 * monotone per node.  It is the console clock (arm_cpu_stamp_ns: the last
 * execute time plus the cycles run since the slice began, carried across
 * CLOCK_CTRL frequency changes), capped at the slice's end like a console
 * stamp.  On the cc2538 energest agreement run it gives the same result as
 * the raw cycles->ns form agent-sim M4 used (arm_cpu_now_ns), to 0.05 of an
 * rtimer tick per 10 s; unlike that form it stays right across a
 * CLOCK_CTRL frequency change (docs/energest.md "Clocks"). */
static int64_t arm_node_state_ns(mixed_node_t *node) {
    const arm_cpu_t *cpu = &node->plat.arm.cpu;
    int64_t t;
    if (cpu->last_execute_us < 0 || cpu->cpu_freq_hz == 0) {
        t = cpu->sim_time_ns;
    } else {
        t = arm_cpu_stamp_ns(cpu);
        if (t > cpu->sim_time_ns) t = cpu->sim_time_ns;
    }
    return mote_state_stamp(node, t);
}
int64_t arm_elf_mote_state_ns(mixed_node_t *node) {
    return arm_node_state_ns(node);
}
static void arm_report_radio_state(mixed_node_t *node, int was, int now) {
    if (was == now || !mote_power_states(node)) return;
    node->env->radio_state_change(node, now, arm_node_state_ns(node));
}
static void arm_nrf54l_state_cb(void *user, int old_state, int new_state) {
    arm_report_radio_state((mixed_node_t *)user, nrf54l_sim_state(old_state),
                           nrf54l_sim_state(new_state));
}
/* A CC2538 WFI with SCR.SLEEPDEEP set enters the power mode SYS_CTRL_PMCTL
 * names (PM0..PM3; Contiki-NG's lpm.c sets both before its WFI); without
 * SLEEPDEEP it is PM0, the plain sleep.  Other cores report plain sleep. */
static int arm_sleep_mode(mixed_node_t *node) {
    arm_platform_t *plat = &node->plat.arm;
    cc2538_soc_t *cc = arm_platform_cc2538(plat);
    const arm_nvic_t *nvic = (const arm_nvic_t *)plat->cpu.nvic;
    if (!cc || !nvic || !(nvic->scr & (1u << 2))) return SIM_CPU_MODE_SLEEP;
    int pm = (int)(cc->sys_ctrl.pmctl & 3u);
    return pm == 0 ? SIM_CPU_MODE_SLEEP : SIM_CPU_MODE_PM1 + pm - 1;
}
static void arm_cpu_power_cb(void *user, int mode) {
    mixed_node_t *node = (mixed_node_t *)user;
    if (!mote_power_states(node)) return;
    if (mode == SIM_CPU_MODE_SLEEP) mode = arm_sleep_mode(node);
    const arm_cpu_t *cpu = &node->plat.arm.cpu;
    node->env->cpu_state_change(node, mode, arm_node_state_ns(node),
                                cpu->lpm_ns - cpu->lpm_rewound_ns);
}
/* CC2538 board LEDs as lanes: lit when the pin is an output driven to the
 * board's active level (arm_platform.c leds[]).  Every DATA/DIR change. */
static const char *const ARM_LED_NAMES[3] = { "led0", "led1", "led2" };
static void arm_cc2538_pins_cb(void *user) {
    mixed_node_t *node = (mixed_node_t *)user;
    if (!mote_power_states(node)) return;
    arm_platform_t *plat = &node->plat.arm;
    cc2538_soc_t *soc = arm_platform_cc2538(plat);
    if (!soc) return;
    for (int l = 0; l < 3; l++) {
        const arm_gpio_pin_t *led = &plat->config->leds[l];
        if (led->port < 0 || led->port >= CC2538_GPIO_NUM_PORTS) continue;
        const cc2538_gpio_port_t *p = &soc->gpio.ports[led->port];
        bool high = (p->data >> led->pin) & 1u;
        bool lit = ((p->dir >> led->pin) & 1u) && (led->active_low ? !high : high);
        bool was = (node->led_lit >> l) & 1u;
        if (lit == was) continue;
        node->led_lit = (uint8_t)(lit ? node->led_lit | (1u << l)
                                      : node->led_lit & ~(1u << l));
        node->env->component_state_change(node, SIM_COMP_LED, l, lit ? 1 : 0,
                                          ARM_LED_NAMES[l], arm_node_state_ns(node));
    }
}
/* A peripheral lane from the SoC (cpu->comp_callback). */
static void arm_component_cb(void *user, int kind, int index, int state,
                             const char *name) {
    mixed_node_t *node = (mixed_node_t *)user;
    if (mote_power_states(node))
        node->env->component_state_change(node, kind, index, state, name,
                                          arm_node_state_ns(node));
}

int arm_elf_mote_boot(mixed_node_t *node, int slot,
                      const char *firmware_path, int node_id,
                      const sim_mote_env_t *env) {
    int idx = slot;
    arm_platform_t *plat = &node->plat.arm;

    /* Platform name comes from the board registry row (Phase 3). */
    const char *plat_name = node->board->name;
    const arm_platform_config_t *pcfg = arm_platform_find(plat_name);
    if (!pcfg) { fprintf(stderr, "Platform '%s' not found\n", plat_name); return -1; }

    arm_platform_init(plat, pcfg);
    /* TrustZone-M split image: the Secure world is loaded first, then the
     * Non-secure world on top (disjoint flash/RAM partitions). The last
     * load wins the libgcc trap symbols, so the NS image — which carries
     * the network stack — gets the fast paths. Boot is from the Secure
     * image's vector table (VTOR = 0). */
    bool tz_split = node->secure_firmware_path[0] != '\0';
    if (tz_split) {
        if (!plat->cpu.tz_enabled) {
            fprintf(stderr, "secure_firmware given but platform '%s' has no "
                    "TrustZone-M\n", plat_name);
            arm_platform_destroy(plat);
            return -1;
        }
        if (arm_load_elf(&plat->cpu, node->secure_firmware_path) != 0) {
            fprintf(stderr, "Cannot load secure firmware: %s\n",
                    node->secure_firmware_path);
            arm_platform_destroy(plat);
            return -1;
        }
    }
    if (arm_load_elf(&plat->cpu, firmware_path) != 0) {
        fprintf(stderr, "Cannot load firmware: %s\n", firmware_path);
        arm_platform_destroy(plat);
        return -1;
    }

    arm_platform_set_console(plat, env->uart_byte, node);
    plat->host.radio_user_data  = node;
    plat->host.radio_set_channel = env->radio_set_channel;
    plat->host.radio_set_power   = env->radio_set_power;
    plat->host.radio_channel_energy = env->channel_energy;

    cc2538_soc_t   *cc_soc   = arm_platform_cc2538(plat);
    nrf52840_soc_t *nrf_soc  = arm_platform_nrf52840(plat);
    nrf54l15_soc_t *nrfl_soc = arm_platform_nrf54l15(plat);
    cc13x2_soc_t   *cc13_soc = arm_platform_cc13x2(plat);
    cc2650_soc_t   *cc2650_soc = arm_platform_cc2650(plat);

    plat->cpu.power_callback     = arm_cpu_power_cb;
    plat->cpu.power_user         = node;
    plat->cpu.comp_callback      = arm_component_cb;
    plat->cpu.comp_user          = node;

    if (cc_soc) {
        /* CC2538-class platform (cc2538dk / openmote / zoul-firefly). */
        cc_soc->gpio.pin_callback  = arm_cc2538_pins_cb;
        cc_soc->gpio.pin_user_data = node;
        node->led_lit = 0;
        node->rf_ctx[0].node_idx  = idx;
        node->rf_ctx[0].radio_idx = 0;
        cc2538_rfcore_set_tx_callback(&cc_soc->rfcore, env->chip_tx_byte,
                                       &node->rf_ctx[0]);
        cc_soc->rfcore.node_id = node_id;
        cc_soc->rfcore.state_callback = env->rfcore_state_change;
        cc_soc->rfcore.energy_fn = env->channel_energy;
        cc_soc->rfcore.energy_user = node;
        cc_soc->rfcore.state_user_data = node;
        cc2538_rfcore_set_channel_callback(&cc_soc->rfcore,
                                            arm_cc_channel_change, node);
        node->air_edge_event.callback = arm_air_edge_cb;
        node->air_edge_event.user_data = node;

        if (pcfg->has_cc1200) {
            node->rf_ctx[1].node_idx  = idx;
            node->rf_ctx[1].radio_idx = 1;
            cc1200_set_rf_listener(&cc_soc->cc1200, env->chip_tx_byte,
                                    &node->rf_ctx[1]);
        }

        /* Seed RFRND and sleep timer uniquely per node. */
        {
            uint32_t h = (uint32_t)node_id;
            h ^= h << 13; h ^= h >> 17; h ^= h << 5;
            h *= 2654435761u;
            h ^= h >> 16;
            cc_soc->rfcore.rfrnd_state = h ? h : 0xDEADBEEF;
            if (*env->verbose)
                printf("  Node %d: rfrnd_seed=0x%08x\n", node_id, h);
        }

        /* Unique IEEE 64-bit ext_addr using Cooja's repeated scheme. */
        uint8_t unique_addr[8] = { (uint8_t)(node_id & 0xFF), (uint8_t)(node_id >> 8),
                                    (uint8_t)(node_id & 0xFF), (uint8_t)(node_id >> 8),
                                    (uint8_t)(node_id & 0xFF), (uint8_t)(node_id >> 8),
                                    (uint8_t)(node_id & 0xFF), (uint8_t)(node_id >> 8) };
        memcpy(cc_soc->rfcore.ext_addr, unique_addr, 8);
    } else if (nrf_soc) {
        /* nRF52840 dongle. The SoC has only one radio (on-die), so
         * only slot 0 is in play. TX bytes flow out through the radio
         * listener; RX bytes flow in via nrf_radio_receive_byte (see
         * mixed_deliver_rf_bytes branch). */
        node->rf_ctx[0].node_idx  = idx;
        node->rf_ctx[0].radio_idx = 0;
        nrf_radio_set_tx_listener(nrf_soc, env->chip_tx_byte,
                                   &node->rf_ctx[0]);
        nrf_soc->radio.state_cb = nrf_radio_state_observer;
        nrf_soc->radio.state_user = node;
        nrf_soc->radio.energy_fn = env->channel_energy;
        nrf_soc->radio.energy_user = node;
        node->radio_state_pushed = true;

        /* FICR.DEVICEADDR per-node — Contiki uses these to derive the
         * IEEE EUI-64 (Nordic OUI f4:ce:36 prepended in platform.c).
         *
         * platform.c copies DEVICEADDR[0] little-endian into the EUI's
         * last 4 bytes, and node_id_init() derives node_id from the last
         * TWO linkaddr bytes — i.e. DEVICEADDR[0]'s top two bytes:
         *   node_id = (b2 << 8) | b3   (b3 = bits 31..24, b2 = 23..16)
         * Put the mote's node id there (Cooja-style deterministic ids —
         * matches the cc2538 repeated-node-id scheme) so single-image
         * firmware like 6tisch/simple-node gets node_id == 1 on node 1
         * and can self-select the coordinator.  Keep a per-node hash in
         * the low half for EUI uniqueness/entropy. */
        uint32_t h = (uint32_t)node_id;
        h ^= h << 13; h ^= h >> 17; h ^= h << 5;
        h *= 2654435761u;
        h ^= h >> 16;
        nrf_soc->ficr.deviceaddr0 = ((uint32_t)(node_id & 0xFF) << 24)
                                  | ((uint32_t)((node_id >> 8) & 0xFF) << 16)
                                  | (h & 0xFFFF);
        nrf_soc->ficr.deviceaddr1 = (uint32_t)node_id;
        nrf_soc->rng.prng_state   = h ? h : 0xDEADBEEF;

        /* nRF doesn't drive a "channel" register the way cc2538 does;
         * the medium currently uses the on-chip 2.4 GHz channel range
         * (11..26) and we let the firmware's RADIO->FREQUENCY land in
         * unmapped IO. Default to channel 26 (matches firmware default
         * "802.15.4 Default channel: 26"). */
        if (*env->verbose)
            printf("  Node %d [nrf52840]: ficr=%08x:%08x prng=%08x\n",
                   node_id, nrf_soc->ficr.deviceaddr1, nrf_soc->ficr.deviceaddr0,
                   nrf_soc->rng.prng_state);
    } else if (nrfl_soc) {
        /* nRF54L15 (DK).  Single on-die 2.4 GHz radio, slot 0.  TX
         * bytes flow out through the radio listener; RX bytes flow in
         * via nrf54l_radio_receive_byte (see mixed_deliver_rf_bytes). */
        node->rf_ctx[0].node_idx  = idx;
        node->rf_ctx[0].radio_idx = 0;
        nrf54l_radio_set_tx_listener(nrfl_soc, env->chip_tx_byte,
                                      &node->rf_ctx[0]);
        nrfl_soc->radio.state_callback  = arm_nrf54l_state_cb;
        nrfl_soc->radio.state_user_data = node;
        node->radio_state_pushed = true;

        /* FICR.INFO.DEVICEID per-node — Contiki's linkaddr-arch.c
         * combines these two 32-bit words with the Nordic OUI
         * (f4:ce:36) into the EUI-64 stored in linkaddr_node_addr.
         * Every node booting from the same FICR snapshot ends up with
         * the same MAC, RPL drops incoming DIOs as self-frames, and
         * the DAG never forms.
         *
         * Same layout as the nRF52840 DEVICEADDR seed above: Contiki
         * copies DEVICEID[0] little-endian into the EUI's last 4 bytes
         * and node_id_init() reads node_id from the last TWO linkaddr
         * bytes, i.e. DEVICEID[0]'s top two bytes. Put the mote's node
         * id there so single-image firmware (6tisch/simple-node) gets
         * node_id == 1 on node 1 and can self-select the coordinator;
         * a pure hash here gave node ids like 8251/16758 and no TSCH
         * coordinator ever on this board. Hash stays in the low half
         * for EUI entropy. */
        uint32_t h = (uint32_t)node_id;
        h ^= h << 13; h ^= h >> 17; h ^= h << 5;
        h *= 2654435761u;
        h ^= h >> 16;
        nrfl_soc->ficr.deviceid0 = ((uint32_t)(node_id & 0xFF) << 24)
                                 | ((uint32_t)((node_id >> 8) & 0xFF) << 16)
                                 | (h & 0xFFFF);
        nrfl_soc->ficr.deviceid1 = (uint32_t)node_id;

        if (*env->verbose)
            printf("  Node %d [nrf54l15]: TX listener installed, "
                   "ficr deviceid=%08x:%08x\n",
                   node_id, nrfl_soc->ficr.deviceid1, nrfl_soc->ficr.deviceid0);
    } else if (cc13_soc) {
        /* CC13x2: Contiki's ieee-addr.c takes the EUI-64 from the factory
         * config (FCFG1 MAC_15_4) unless CCFG overrides it, and
         * node_id_init() reads the node id from its last two bytes. Same
         * Cooja-style repeated scheme as the cc2538 boards. */
        uint8_t eui[8] = { 0x00, 0x12, 0x4B, 0x00,
                           (uint8_t)(node_id >> 8), (uint8_t)(node_id & 0xFF),
                           (uint8_t)(node_id >> 8), (uint8_t)(node_id & 0xFF) };
        cc13x2_soc_set_ieee_addr(cc13_soc, eui);
        /* One RF core, two medium slots by band: proprietary (sub-GHz)
         * frames leave on slot 1, IEEE (2.4 GHz) on slot 0 — the
         * convention sim_radio_bus_push_channel registers spectra by. */
        node->rf_ctx[0].node_idx  = idx;
        node->rf_ctx[0].radio_idx = 0;
        node->rf_ctx[1].node_idx  = idx;
        node->rf_ctx[1].radio_idx = 1;
        cc13x2_rfc_set_tx_listener(&cc13_soc->rfc, env->chip_tx_byte,
                                   &node->rf_ctx[1], &node->rf_ctx[0]);
        cc13x2_rfc_set_channel_energy_query(&cc13_soc->rfc,
                                            env->channel_energy, node);
        cc13_soc->rfc.node_id = node_id;
        if (*env->verbose)
            printf("  Node %d [cc13x2]: ieee=%02x%02x%02x%02x%02x%02x%02x%02x\n",
                   node_id, eui[0], eui[1], eui[2], eui[3], eui[4], eui[5],
                   eui[6], eui[7]);
    } else if (cc2650_soc) {
        /* CC2650: Contiki's ieee-addr.c takes the EUI-64 from the factory
         * config (FCFG1 MAC_15_4) unless CCFG overrides it, and
         * node_id_init() reads the node id from its last two bytes. Same
         * Cooja-style repeated scheme as the cc13x2 boards. */
        uint8_t eui[8] = { 0x00, 0x12, 0x4B, 0x00,
                           (uint8_t)(node_id >> 8), (uint8_t)(node_id & 0xFF),
                           (uint8_t)(node_id >> 8), (uint8_t)(node_id & 0xFF) };
        cc2650_soc_set_ieee_addr(cc2650_soc, eui);
        /* One RF core, one medium slot: IEEE (2.4 GHz) on slot 0. */
        node->rf_ctx[0].node_idx  = idx;
        node->rf_ctx[0].radio_idx = 0;
        cc2650_rfc_set_tx_listener(&cc2650_soc->rfc, env->chip_tx_byte,
                                   &node->rf_ctx[0]);
        cc2650_rfc_set_channel_energy_query(&cc2650_soc->rfc,
                                            env->channel_energy, node);
        cc2650_soc->rfc.node_id = node_id;
        if (*env->verbose)
            printf("  Node %d [cc2650]: ieee=%02x%02x%02x%02x%02x%02x%02x%02x\n",
                   node_id, eui[0], eui[1], eui[2], eui[3], eui[4], eui[5],
                   eui[6], eui[7]);
    }

    arm_cpu_reset(&plat->cpu);
    /* Everything below runs before the node's first execute, outside
     * simulated time: the kernel starts the node at its start time, not
     * after these cycles.  Console lines written now are stamped with the
     * kernel's time (arm_mote_console_time_ns). */
    node->booting = true;

    /* Split image: run the Secure world's boot (SAU/SPU/ITNS setup, its own
     * Contiki init) up to the BLXNS hand-off, so the run-to-main below finds
     * the Non-secure image's main() and patches the right world. Bounded so
     * a Secure world that never hands off cannot hang node init. */
    if (tz_split) {
        int64_t limit = plat->cpu.cycles + 200000000;   /* ~1.5 s @128 MHz */
        while (plat->cpu.secure && (int64_t)plat->cpu.cycles < limit)
            arm_step(&plat->cpu, 256);
        if (plat->cpu.secure)
            fprintf(stderr, "  Node %d [ARM]: WARNING: secure world did not hand "
                    "off to the normal world within the boot budget\n", node_id);
        else
            printf("  Node %d [ARM]: secure world handed off to the normal world "
                   "at %lld cycles (sg=%llu bxns=%llu)\n", node_id,
                   (long long)plat->cpu.cycles,
                   (unsigned long long)plat->cpu.tz_sg_count,
                   (unsigned long long)plat->cpu.tz_bxns_count);
    }

    uint32_t main_addr = arm_elf_find_symbol(firmware_path, "main") & ~1u;
    if (main_addr) {
        for (int s = 0; s < 500000; s++) {
            arm_step(&plat->cpu, 1);
            if ((plat->cpu.reg[ARM_PC] & ~1u) == main_addr)
                break;
        }
        printf("  Node %d [ARM]: ran to main (0x%08x) in %lld cycles\n",
               node_id, main_addr, (long long)plat->cpu.cycles);

        /* Patch node_id (uint16_t, little-endian) */
        uint32_t nid_addr = arm_elf_find_symbol(firmware_path, "node_id");
        if (nid_addr) {
            nid_addr &= ~1u;
            arm_write8(&plat->cpu, nid_addr, (uint8_t)(node_id & 0xFF));
            arm_write8(&plat->cpu, nid_addr + 1, (uint8_t)(node_id >> 8));
            printf("  Node %d [ARM]: patched node_id at 0x%08x\n", node_id, nid_addr);
        }

        /* Patch linkaddr_node_addr */
        uint32_t la_addr = arm_elf_find_symbol(firmware_path, "linkaddr_node_addr");
        if (la_addr) {
            la_addr &= ~1u;
            /* Cooja-compatible: {id>>8, id&0xff} repeated 4 times */
            uint8_t la_bytes[8] = { (uint8_t)(node_id >> 8), (uint8_t)(node_id & 0xFF),
                                     (uint8_t)(node_id >> 8), (uint8_t)(node_id & 0xFF),
                                     (uint8_t)(node_id >> 8), (uint8_t)(node_id & 0xFF),
                                     (uint8_t)(node_id >> 8), (uint8_t)(node_id & 0xFF) };
            for (int b = 0; b < 8; b++)
                arm_write8(&plat->cpu, la_addr + (uint32_t)b, la_bytes[b]);
            printf("  Node %d [ARM]: patched linkaddr_node_addr at 0x%08x\n",
                   node_id, la_addr);
        }
    } else {
        printf("  Node %d [ARM]: 'main' symbol not found, skipping crt0 run\n", node_id);
    }

    /* Run past Contiki main() and platform peripheral setup until at least
     * one event is scheduled (SysTick, sleep timer, or GPTimer).  Without
     * this, the multinode event loop wakes the ARM at node_start_ns, runs
     * a handful of instructions, then asks "next_event_cycle?" — which is
     * still INT64_MAX because the firmware hasn't finished configuring its
     * timer peripherals yet — and schedules the next wakeup for infinity.
     * That's the root cause of the arm-multinode silent no-op bug.
     *
     * Mirror msp430_elf_mote_boot's pattern: run in 10k-cycle batches up
     * to an 8M-cycle budget, break as soon as event_queue has something
     * in it. */
    {
        int64_t limit = plat->cpu.cycles + 8000000;
        while ((int64_t)plat->cpu.cycles < limit) {
            arm_step_until(&plat->cpu, plat->cpu.cycles + 10000);
            if (plat->cpu.event_queue != NULL) break;
        }
        /* Run past the first scheduled event so that early-boot stack
         * initialization (stack_check_init) completes before the multinode
         * simulation starts.  Without this, format_str_v reads 0xCDCDCDCD
         * from an uninitialized stack slot and loops for ~3.4B iterations. */
        if (plat->cpu.event_queue != NULL &&
            plat->cpu.next_event_cycle > (int64_t)plat->cpu.cycles) {
            arm_step_until(&plat->cpu, plat->cpu.next_event_cycle + 100000);
        }
    }
    node->booting = false;
    /* Idle-loop skipping (opt-in): from here on, the slices this node runs
     * may let the CPU fall behind while it repeats a proven fixed-point
     * iteration (arm_elf_mote_tick, include/arm/arm_idle.h). */
    arm_idle_enable(&plat->cpu, node->idle_skip);
    node->idle_skip = plat->cpu.idle.enabled;   /* false if it could not be */
    node->idle_wait = 0;

    printf("  Node %d [ARM] initialized: PC=0x%08x SP=0x%08x cycles=%lld eq=%s next_ev=%lld\n",
           node_id, plat->cpu.reg[ARM_PC], plat->cpu.reg[ARM_SP],
           (long long)plat->cpu.cycles,
           plat->cpu.event_queue ? "yes" : "nil",
           (long long)plat->cpu.next_event_cycle);
    return 0;
}

/* ============================================================
 * Radio endpoint ops + bus registration
 * ============================================================ */

static int arm_radio_rxfifo_available(void *m) {
    mixed_node_t *node = (mixed_node_t *)m;
    cc2538_soc_t   *cc_soc   = arm_platform_cc2538(&node->plat.arm);
    nrf52840_soc_t *nrf_soc  = arm_platform_nrf52840(&node->plat.arm);
    nrf54l15_soc_t *nrfl_soc = arm_platform_nrf54l15(&node->plat.arm);
    if (cc_soc) {
        cc2538_rfcore_t *rf = &cc_soc->rfcore;
        int avail = RF_RXFIFO_SIZE - (rf->rxfifo_len - rf->rxfifo_rd);
        const arm_platform_config_t *pcfg = node->plat.arm.config;
        if (pcfg && pcfg->has_cc1200) {
            int cc1200_avail = 128 - cc_soc->cc1200.rx_count;
            if (cc1200_avail < avail) avail = cc1200_avail;
        }
        return avail;
    }
    if (nrf_soc || nrfl_soc) {
        /* EasyDMA — no shared fixed-size FIFO; parser drops bytes when
         * not in RX state. */
        return 128;
    }
    if (arm_platform_cc13x2(&node->plat.arm) ||
        arm_platform_cc2650(&node->plat.arm)) {
        /* The RF core writes frames into RAM data entries; a full queue
         * is its own RX_BUF_FULL, not bus backpressure. */
        return 255;
    }
    return 0;
}
static void arm_radio_receive_byte(void *m, uint8_t byte, int8_t rssi) {
    mixed_node_t *node = (mixed_node_t *)m;
    arm_idle_touch(node);
    cc2538_soc_t   *cc_soc   = arm_platform_cc2538(&node->plat.arm);
    nrf52840_soc_t *nrf_soc  = arm_platform_nrf52840(&node->plat.arm);
    nrf54l15_soc_t *nrfl_soc = arm_platform_nrf54l15(&node->plat.arm);
    if (cc_soc) {
        const arm_platform_config_t *pcfg = node->plat.arm.config;
        cc_soc->rfcore.rx_rssi = rssi;
        cc2538_rfcore_receive_byte(&cc_soc->rfcore, byte);
        if (pcfg && pcfg->has_cc1200) {
            cc_soc->cc1200.rx_rssi = rssi;
            cc1200_receive_byte(&cc_soc->cc1200, byte);
        }
    }
    if (nrf_soc) {
        nrf_soc->radio.rx_rssi = rssi;
        nrf_radio_receive_byte(nrf_soc, byte);
    }
    if (nrfl_soc) nrf54l_radio_receive_byte(nrfl_soc, byte);
    cc13x2_soc_t *cc13 = arm_platform_cc13x2(&node->plat.arm);
    if (cc13) cc13x2_rfc_receive_byte(&cc13->rfc, byte, rssi);
    cc2650_soc_t *cc2650 = arm_platform_cc2650(&node->plat.arm);
    if (cc2650) cc2650_rfc_receive_byte(&cc2650->rfc, byte, rssi);
}
static bool arm_radio_rx_busy(void *m) { (void)m; return false; }
/* The CC1200 (radio slot 1 on a Firefly-class board) says how wide the PHR
 * after its sync word is; the 2.4 GHz rfcore has no such PHR. */
static int arm_radio_tx_phr_len(void *m, int radio) {
    mixed_node_t *node = (mixed_node_t *)m;
    cc2538_soc_t *cc_soc = arm_platform_cc2538(&node->plat.arm);
    const arm_platform_config_t *pcfg = node->plat.arm.config;
    if (radio != 1 || !cc_soc || !pcfg || !pcfg->has_cc1200) return 0;
    return cc1200_tx_phr_len(&cc_soc->cc1200);
}
/* A transmission starts reaching the node (the bus's on_air notice): the
 * channel's energy its CC2538 CCA and RSSI read changes, an input the CPU
 * does not see itself.  Idle skip only. */
static void arm_cc_radio_on_air(void *m, int64_t end_ns) {
    (void)end_ns;
    mixed_node_t *node = (mixed_node_t *)m;
    if (__builtin_expect(!node->idle_skip, 1)) return;
    arm_idle_touch(node);
    arm_air_edge_rearm(node);
}
static const mote_radio_ops_t arm_radio_ops = {
    arm_radio_receive_byte, arm_radio_rxfifo_available, arm_radio_rx_busy,
    NULL /* rx_stall */, NULL /* current_channel */, NULL /* mark_collisions */,
    arm_cc_radio_on_air, NULL /* receive_byte_at */, arm_radio_tx_phr_len
};

/* nrf54l15 variant: same endpoint plus the RX-stall recovery op (M9.5).
 * The bus only arms its per-receiver stall timer when rx_stall is set,
 * so other ARM platforms don't pay for timer events they ignore. */
static void arm54l_radio_rx_stall(void *m) {
    mixed_node_t *node = (mixed_node_t *)m;
    arm_idle_touch(node);
    nrf54l15_soc_t *nrfl_soc = arm_platform_nrf54l15(&node->plat.arm);
    if (nrfl_soc) nrf54l_radio_rx_stall(nrfl_soc);
}
static const mote_radio_ops_t arm54l_radio_ops = {
    arm_radio_receive_byte, arm_radio_rxfifo_available, arm_radio_rx_busy,
    arm54l_radio_rx_stall, NULL /* current_channel */, NULL /* mark_collisions */,
    NULL /* on_air */, NULL /* receive_byte_at */, NULL /* tx_phr_len */
};

/* nrf52840 variant: same endpoint plus the RX-stall recovery op. Without it,
 * a mid-frame reception truncated by a collision (routine on a multi-hop
 * router that hears two neighbours) never fires a terminal RX event, so the
 * nrf_802154 driver's psdu_being_received flag stays set and the node can
 * never transmit again — breaking RPL past the first hop. */
static void armnrf_radio_rx_stall(void *m) {
    mixed_node_t *node = (mixed_node_t *)m;
    arm_idle_touch(node);
    nrf52840_soc_t *nrf_soc = arm_platform_nrf52840(&node->plat.arm);
    if (nrf_soc) nrf_radio_rx_stall(nrf_soc);
}
/* cc13x2 variant: the RF core abandons a frame whose stream died. */
static void armcc13_radio_rx_stall(void *m) {
    mixed_node_t *node = (mixed_node_t *)m;
    arm_idle_touch(node);
    cc13x2_soc_t *soc = arm_platform_cc13x2(&node->plat.arm);
    if (soc) cc13x2_rfc_rx_stall(&soc->rfc);
}
static const mote_radio_ops_t armcc13_radio_ops = {
    arm_radio_receive_byte, arm_radio_rxfifo_available, arm_radio_rx_busy,
    armcc13_radio_rx_stall, NULL /* current_channel */, NULL /* mark_collisions */,
    NULL /* on_air */, NULL /* receive_byte_at */, NULL /* tx_phr_len */
};

/* cc2650 variant: the RF core abandons a frame whose stream died. */
static void armcc2650_radio_rx_stall(void *m) {
    mixed_node_t *node = (mixed_node_t *)m;
    arm_idle_touch(node);
    cc2650_soc_t *soc = arm_platform_cc2650(&node->plat.arm);
    if (soc) cc2650_rfc_rx_stall(&soc->rfc);
}
static const mote_radio_ops_t armcc2650_radio_ops = {
    arm_radio_receive_byte, arm_radio_rxfifo_available, arm_radio_rx_busy,
    armcc2650_radio_rx_stall, NULL /* current_channel */, NULL /* mark_collisions */,
    NULL /* on_air */, NULL /* receive_byte_at */, NULL /* tx_phr_len */
};

static const mote_radio_ops_t armnrf_radio_ops = {
    arm_radio_receive_byte, arm_radio_rxfifo_available, arm_radio_rx_busy,
    armnrf_radio_rx_stall, NULL /* current_channel */, NULL /* mark_collisions */,
    NULL /* on_air: the CCA asks the bus's channel energy */, NULL /* receive_byte_at */,
    NULL /* tx_phr_len */
};

void arm_elf_mote_register_radio(mixed_node_t *node, int slot,
                                 sim_radio_bus_t *bus) {
    /* Chips that parse the byte stream behind a state guard
     * (cc2538_rfcore, nrf54l15) take one kernel RX_BYTE event per on-air byte;
     * nrf52840's DMA-style RADIO needs whole frames (per-byte
     * regressed 4-node RPL convergence — see 9ebe99a investigation),
     * so it stays BATCH. */
    bool nrf54l = arm_platform_nrf54l15(&node->plat.arm) != NULL;
    bool nrf52  = arm_platform_nrf52840(&node->plat.arm) != NULL;
    /* All ARM radio models take per-byte delivery now.  nRF52840 was the
     * last BATCH holdout ("DMA-style"), but its RX state machine is
     * per-byte internally (WAIT_PREAMBLE→SFD→PHR→PAYLOAD) and BATCH
     * collapsed the whole frame onto the end-of-air instant: FRAMESTART,
     * the PHR byte, and CRCOK all landed at once, so the Contiki driver's
     * poll-mode receiving_packet() (powered && RX && PHR valid && no CRC
     * event) could never observe a frame IN FLIGHT.  TSCH's ACK wait
     * relies on exactly that to extend past its deadline — with BATCH
     * every enhanced ACK arrived whole after the deadline (radio already
     * off → bus queued it) and unicast TX never got acknowledged.
     * Per-byte delivery spreads bytes over real air time, same as
     * cc2538/nrf54l15. */
    sim_radio_delivery_mode_t mode = SIM_RADIO_DELIVERY_PER_BYTE;
    (void)0;
    bool cc13 = arm_platform_cc13x2(&node->plat.arm) != NULL;
    bool cc2650 = arm_platform_cc2650(&node->plat.arm) != NULL;
    const mote_radio_ops_t *ops = nrf54l ? &arm54l_radio_ops
                                : nrf52  ? &armnrf_radio_ops
                                : cc13   ? &armcc13_radio_ops
                                : cc2650 ? &armcc2650_radio_ops
                                         : &arm_radio_ops;
    sim_radio_bus_register(bus, slot, ops, node, mode, /*caps=*/0);
}

/* Per-node "peripherals": only the nRF54L15 SoC has an SPI chip list today,
 * so every other ARM board reports no support and the list is ignored. */
int arm_elf_mote_configure_peripherals(mixed_node_t *node,
                                       const sim_peripheral_config_t *list,
                                       int count, const sim_mote_env_t *env) {
    nrf54l15_soc_t *soc = arm_platform_nrf54l15(&node->plat.arm);
    if (!soc)
        return 1;
    nrf54l15_soc_clear_spi_chips(soc);
    for (int k = 0; k < count; k++) {
        const sim_peripheral_config_t *pc = &list[k];
        if (nrf54l15_soc_attach_spi_chip(soc, pc->chip, pc->spim,
                                         pc->cs_port, pc->cs_pin) < 0) {
            fprintf(stderr, "Node %d: cannot attach peripheral '%s' on SPIM%02d "
                    "CS P%d.%02d\n", node->id, pc->chip, pc->spim, pc->cs_port, pc->cs_pin);
            return -1;
        }
        if (*env->verbose)
            printf("  Node %d: %s on SPIM%02d, CS P%d.%02d\n",
                   node->id, pc->chip, pc->spim, pc->cs_port, pc->cs_pin);
    }
    return 0;
}

/* ============================================================
 * Cooja-style execute tick (ex runner tick_one_arm)
 * ============================================================ */

/* ============================================================
 * Idle-loop skipping (opt-in; include/arm/arm_idle.h, docs/idle-skip.md)
 *
 * The kernel keeps waking an active node every microsecond, exactly as
 * without skipping: the event queue, its sequence numbers and every other
 * node see the same run.  What changes is that a slice which would only
 * repeat a proven fixed-point iteration does not run the CPU: it does the
 * slice's bookkeeping (the step_micros accumulator, the pinned times) and
 * moves the model's position to where the slice would have left the core
 * (arm_idle_predict).  The CPU is brought there, exactly, the first time
 * anything needs it: the next slice the proof does not cover, a radio byte,
 * console input, a reader of its cycles, PC or memory.  The fields a
 * slice's end derives from the cycle count are set then.
 * ============================================================ */

/* Run the CPU up to where the lazy slices left it. */
static void __attribute__((noinline)) arm_idle_settle(mixed_node_t *node) {
    arm_cpu_t *cpu = &node->plat.arm.cpu;
    arm_idle_state_t *s = &cpu->idle;
    if (!s->lazy) return;
    s->lazy = false;
    arm_idle_catch_up(cpu);
    cpu->sim_time_ns = s->lazy_sim_ns;
    cpu->anchor_sim_time_ns = s->lazy_sim_ns;
    cpu->anchor_cycles = cpu->cycles;
    arm_cpu_stamp_set(cpu, cpu->last_execute_us * 1000LL);
}

/* Something outside the CPU is about to read it (look: settle) or change
 * it, or an input it does not see itself (touch: settle and drop the
 * proof). */
static inline void arm_idle_look(const sim_mote_t *m) {
    mixed_node_t *node = MOTE_IMPL(m);
    if (__builtin_expect(node->idle_skip, 0) && node->plat.arm.cpu.idle.lazy)
        arm_idle_settle(node);
}
static inline void arm_idle_touch(mixed_node_t *node) {
    if (__builtin_expect(!node->idle_skip, 1)) return;
    arm_cpu_t *cpu = &node->plat.arm.cpu;
    if (cpu->idle.state == ARM_IDLE_OFF) return;
    arm_idle_settle(node);
    arm_idle_drop(cpu, ARM_IDLE_WHY_EXTERNAL);
}

/* Nothing outside the proof watches this node's slices: no debugger, no
 * co-processor, no clock deviation (whose per-slice rounding the lazy
 * bookkeeping does not repeat), no queued frames. */
static bool arm_idle_slice_plain(const mixed_node_t *node, double deviation) {
    const arm_cpu_t *cpu = &node->plat.arm.cpu;
    return deviation == 1.0 && !cpu->gdb_stub && cpu->dbg_count == 0 &&
           !cpu->dbg_halted && !cpu->coproc && !cpu->stopping &&
           cpu->micro_clock_ready && cpu->cpu_freq_hz > 0 &&
           node->env->radio_bus->emu_rx_queue[node->slot].count == 0;
}

/* The tick's idle-skip half: ARM_IDLE_TICK_LAZY, the slice was done
 * without running the CPU; _RUN, run it; _CHECK, run it and then check its
 * landing against cpu->idle.predicted (arm_idle_check_slice). */
enum { ARM_IDLE_TICK_RUN, ARM_IDLE_TICK_LAZY, ARM_IDLE_TICK_CHECK };
/* Out of line and cold: most slices never call it, and the tick it would
 * be inlined into runs for every slice of every node. */
static int __attribute__((noinline, cold))
arm_idle_tick(mixed_node_t *node, int64_t sim_ns, int64_t t_us,
              int64_t jump_us, double deviation) {
    arm_cpu_t *cpu = &node->plat.arm.cpu;
    arm_idle_state_t *s = &cpu->idle;
    /* No proof.  The CPU's cooldown (set by a failed attempt or a dropped
     * proof) becomes the mote's countdown, this slice counting as one. */
    if (s->state == ARM_IDLE_OFF) {
        if (s->cooldown > 0) {
            node->idle_wait = s->cooldown - 1;
            s->cooldown = 0;
            return ARM_IDLE_TICK_RUN;
        }
        bool proven = !cpu->cpu_off && arm_idle_slice_plain(node, deviation) &&
                      arm_idle_prove(cpu);
        if (!proven) {
            node->idle_wait = s->cooldown;
            s->cooldown = 0;
            return ARM_IDLE_TICK_RUN;
        }
    }
    bool plain = arm_idle_slice_plain(node, deviation);
    /* arm_step_micros(cpu, jump_us, 1)'s target, without stepping. */
    int64_t target = cpu->last_micros_cycles +
        ((cpu->last_micros_delta + jump_us + 1) * (int64_t)cpu->cpu_freq_hz) / 1000000LL;
    if (s->state == ARM_IDLE_LATCHED) {
        arm_idle_pos_t to;
        if (plain && arm_idle_predict(cpu, &s->model, target, &to) &&
            arm_idle_safe(cpu, &to)) {
            cpu->last_micros_delta += jump_us;
            s->model = to;
            s->lazy = true;
            s->lazy_sim_ns = sim_ns;
            s->lazy_slices++;
            s->gained++;
            arm_idle_count_lazy();
            /* What the slice's end pins; the cycle-derived fields
             * (anchor_cycles, the console clock) wait for the settle. */
            cpu->sim_time_ns = sim_ns;
            cpu->anchor_sim_time_ns = sim_ns;
            cpu->last_execute_us = t_us;
            return ARM_IDLE_TICK_LAZY;
        }
        arm_idle_settle(node);
        arm_idle_drop(cpu, ARM_IDLE_WHY_EVENT);
        return ARM_IDLE_TICK_RUN;
    }
    /* ARM_IDLE_VALIDATING: run the slice for real, predicted first. */
    if (!plain || !arm_idle_predict(cpu, &s->phys, target, &s->predicted) ||
        !arm_idle_safe(cpu, &s->predicted)) {
        arm_idle_drop(cpu, ARM_IDLE_WHY_MODEL);
        return ARM_IDLE_TICK_RUN;
    }
    return ARM_IDLE_TICK_CHECK;
}

/* Mirror of the MSP430 execute tick for ARM/CC2538 nodes.  Applies the same
 * Cooja MspClock-style per-node clock deviation, pins sim_time_ns across
 * the slice, uses arm_step_micros for cycle-accurate accumulation, and
 * returns the next-event lead time so the caller can self-schedule. */
int64_t arm_elf_mote_tick(mixed_node_t *node, int64_t sim_ns) {
    arm_cpu_t *cpu = &node->plat.arm.cpu;
    int64_t t_us = sim_ns / 1000LL;
    int64_t jump_us = 0;

    if (cpu->last_execute_us >= 0) {
        jump_us = t_us - cpu->last_execute_us;
        if (jump_us < 0) jump_us = 0;
    }

    /* Apply clock deviation (Cooja MspClock drift simulation) */
    double deviation = mote_clock_deviation(node);
    if (deviation != 1.0 && jump_us > 0) {
        double exact = (double)jump_us * deviation;
        jump_us = (int64_t)exact;
        cpu->step_cycle_remainder += exact - (double)jump_us;
        if (cpu->step_cycle_remainder > 1.0) {
            jump_us++;
            cpu->step_cycle_remainder -= 1.0;
        }
    }

    bool idle_check = false;
    if (__builtin_expect(node->idle_skip, 0)) {
        if (node->idle_wait > 0) {
            node->idle_wait--;      /* no attempt due yet */
        } else {
            int r = arm_idle_tick(node, sim_ns, t_us, jump_us, deviation);
            if (r == ARM_IDLE_TICK_LAZY)
                return 0;   /* an active core: the next slice is 1 µs on, as unskipped */
            idle_check = r == ARM_IDLE_TICK_CHECK;
        }
    }

    /* Match Cooja's execute(t, duration): peripheral events raised
     * during this slice should be scheduled relative to the scheduler's
     * time t, not a cycle-derived local time. Pin sim_time_ns before
     * and after, AND re-anchor cycles → ns conversion so freq changes
     * during the slice don't drift sim_time_ns away from sim_ns. */
    cpu->sim_time_ns = sim_ns;
    cpu->anchor_sim_time_ns = sim_ns;
    cpu->anchor_cycles = cpu->cycles;
    if (cpu->last_execute_us >= 0) arm_cpu_stamp_set(cpu, cpu->last_execute_us * 1000LL);
    cpu->anchor_lpm_ns = cpu->lpm_ns;
    int64_t cycles_before = cpu->cycles;
    int64_t returned_us = arm_step_micros(cpu, jump_us, 1);
    /* Lockstep co-processor (nRF54L15 FLPR RV32E): advance it by the same
     * cycle budget the M33 just spent, sharing one wall-clock timeline. */
    if (cpu->coproc_step)
        cpu->coproc_step(cpu->coproc, cpu->cycles - cycles_before);
    cpu->sim_time_ns = sim_ns;
    cpu->anchor_sim_time_ns = sim_ns;
    cpu->anchor_cycles = cpu->cycles;
    cpu->anchor_lpm_ns = cpu->lpm_ns;

    returned_us = mote_unscale_hint_us(returned_us, deviation);

    cpu->last_execute_us = t_us;
    arm_cpu_stamp_set(cpu, t_us * 1000LL);
    if (__builtin_expect(idle_check, 0))
        arm_idle_check_slice(cpu);
    return returned_us;
}

/* ============================================================
 * Mote vtable adapters (M38 — moved from the runner; §3.19).
 *
 * Character-identical to the runner's arm_mote_* functions, with the
 * runner-global seams rewired through the mote (nodes[idx] → MOTE_IMPL(m),
 * &radio_bus → node->env->radio_bus, &sim_rt → node->env->sim,
 * emu_rx_queue_drain → sim_radio_bus_drain_rx).  The GDB poll consults the
 * CPU's own cpu->gdb_stub back-pointer (set by the gdb service, M37).
 * ============================================================ */

static int64_t arm_mote_sim_time_ns(const sim_mote_t *m) {
    return MOTE_IMPL(m)->plat.arm.cpu.sim_time_ns;
}
static int64_t arm_mote_cycles(const sim_mote_t *m) {
    arm_idle_look(m);
    return MOTE_IMPL(m)->plat.arm.cpu.cycles;
}
static uint32_t arm_mote_freq_hz(const sim_mote_t *m) {
    return MOTE_IMPL(m)->plat.arm.cpu.cpu_freq_hz;
}

/* Cycle-derived "now" in ns for the UI/timeline rf-state event (Phase 10
 * M53): the raw cycles→ns of arm_cpu_now_ns(), NOT the pinned sim_time_ns —
 * matching the runner's historical computation so the timeline timestamps
 * are byte-identical.  The power-state stamps (energest) do not use it: they
 * take the console clock, arm_node_state_ns() above. */
int64_t arm_elf_mote_now_ns(const sim_mote_t *m) {
    arm_idle_look(m);   /* a skipping node's cycles are caught up first */
    return arm_cpu_now_ns(&MOTE_IMPL(m)->plat.arm.cpu);
}

/* The simulated time the CPU's current cycle stands for.  A tick at t runs
 * the CPU from its last execute up to t (Cooja's execute(t, duration)), so a
 * cycle inside the slice is the last execute time plus the cycles run since
 * the slice began.  Unlike arm_elf_mote_now_ns this leaves out the cycles
 * spent before the first execute (boot), which put the raw count ahead of
 * simulated time by a constant (14 ms on the nRF54L15 shell image).  Used to
 * stamp console lines (the console_time_ns op): the same between the JIT
 * and the interpreter, and never earlier than the line before.
 *
 * A line written while the node boots (arm_elf_mote_boot's run to main,
 * before any execute) carries the kernel's time: 0 for a configured node,
 * the time of the reboot or `add` for the others.  Its sim_time_ns counts
 * the boot cycles from 0 instead, so a Zephyr banner on the CC1312R7 read
 * 0.005 and the first line of the run after it 0.001. */
static int64_t arm_node_console_time_ns(const mixed_node_t *node);
static int64_t arm_mote_console_time_ns(const sim_mote_t *m) {
    arm_idle_look(m);   /* a skipping node's clock is caught up first */
    return arm_node_console_time_ns(MOTE_IMPL(m));
}
/* No arm_idle_look here: the RADIO's state observer calls this from inside
 * an execute step, where the CPU is running and not skipping. */
static int64_t arm_node_console_time_ns(const mixed_node_t *node) {
    const arm_cpu_t *cpu = &node->plat.arm.cpu;
    if (node->booting) return sim_runtime_now_ns(node->env->sim);
    if (cpu->last_execute_us < 0 || cpu->cpu_freq_hz == 0) return cpu->sim_time_ns;
    /* The console clock starts at the last execute time each time an
     * execute step starts or ends (the tick, a sync to a radio byte or to
     * console input, a debugger release), and carries across CLOCK_CTRL
     * frequency changes, which re-set anchor_cycles mid-slice. */
    int64_t t = arm_cpu_stamp_ns(cpu);
    return t < cpu->sim_time_ns ? t : cpu->sim_time_ns;
}

/* Air edges (idle skip).  A CC2538's FSMSTAT1.CCA and RSSI follow the
 * channel's energy (sim_radio_bus_channel_energy), and cc2538_idle_io
 * takes FSMSTAT1 as a pure read: a skipped polling loop holds what it
 * read.  So every change of that energy must reach the node.  A window's
 * start comes as the bus's on_air notice (arm_cc_radio_on_air: an input);
 * its end, and the start of any window already on a channel the radio
 * tunes to, has an event here: air_edge_event at the next edge the bus
 * knows of.  Skipping ends at every event, so none runs past an edge.  The
 * event does nothing else; without idle skip it is never armed. */
static void arm_air_edge_rearm(mixed_node_t *node) {
    if (!node->idle_skip) return;
    arm_cpu_t *cpu = &node->plat.arm.cpu;
    if (cpu->cpu_freq_hz == 0) return;
    arm_cancel_event(cpu, &node->air_edge_event);
    int64_t now = arm_node_console_time_ns(node);
    int64_t edge = sim_radio_bus_next_air_edge(node->env->radio_bus, node->env->sim,
                                               node->slot, 0, now);
    int64_t stamp = arm_cpu_stamp_ns(cpu);
    /* An edge at or before the core's own time is already seen by a read
     * now; arming for it would fire at this cycle and re-arm for the same
     * edge, forever.  Skip to the first edge past the core. */
    while (edge != INT64_MAX && edge <= stamp)
        edge = sim_radio_bus_next_air_edge(node->env->radio_bus, node->env->sim,
                                           node->slot, 0, edge);
    if (edge == INT64_MAX) return;
    int64_t cycle = cpu->cycles + cpu_ns_to_cycles_ceil(edge - stamp, cpu->cpu_freq_hz);
    arm_schedule_event(cpu, &node->air_edge_event, cycle);
}
static void arm_air_edge_cb(void *user, cpu_event_t *ev) {
    (void)ev;
    arm_air_edge_rearm((mixed_node_t *)user);
}
/* The rfcore's channel change: the runner's, then the air edge on the new
 * channel. */
static void arm_cc_channel_change(void *user, int channel) {
    mixed_node_t *node = (mixed_node_t *)user;
    if (node->env->rfcore_channel_change)
        node->env->rfcore_channel_change(node, channel);
    arm_air_edge_rearm(node);
}

/* power_resync: every lane's current state, stamped t_ns. */
static void arm_mote_power_resync(sim_mote_t *m, int64_t t_ns) {
    mixed_node_t *node = MOTE_IMPL(m);
    if (!mote_power_states(node)) return;
    arm_platform_t *plat = &node->plat.arm;
    /* Every lane is stamped t_ns: the node's clock may stand anywhere (a
     * boot runs it ahead of simulated time before the run begins). */
    node->state_stamp_ns = t_ns;
    node->state_stamp_forced = true;
    int64_t t = t_ns;
    node->env->cpu_state_change(node, plat->cpu.cpu_off ? arm_sleep_mode(node)
                                                        : SIM_CPU_MODE_ACTIVE, t,
                                plat->cpu.lpm_ns - plat->cpu.lpm_rewound_ns);
    cc2538_soc_t *cc = arm_platform_cc2538(plat);
    nrf52840_soc_t *nrf = arm_platform_nrf52840(plat);
    nrf54l15_soc_t *nrfl = arm_platform_nrf54l15(plat);
    if (cc) {
        node->env->radio_state_change(node, arm_elf_mote_rf_sim_state(cc->rfcore.state), t);
        node->led_lit = 0;
        arm_cc2538_pins_cb(node);
        cc2538_sys_ctrl_report_gates(&cc->sys_ctrl);
    } else if (nrf) {
        node->env->radio_state_change(node, nrf52_sim_state(nrf->radio.state,
                                                            nrf_radio_receiving(nrf)), t);
        nrf52840_report_run_states(nrf);
    } else if (nrfl) {
        node->env->radio_state_change(node, nrf54l_sim_state((int)nrfl->radio.state), t);
    }
    node->state_stamp_forced = false;
}

/* Classify a cc2538 RF-core state (RF_STATE_*) into a sim_radio_state_t value
 * for the UI/timeline rf-state handler (Phase 10 M61) — keeps the chip enum
 * out of the runner.  Returns the sim_radio_state_t as int. */
int arm_elf_mote_rf_sim_state(int rf_state) {
    if ((rf_state >= RF_STATE_TX_CALIBR && rf_state <= RF_STATE_TX_RX_TRANSIT) ||
        rf_state == RF_STATE_ACK_CALIBR || rf_state == RF_STATE_ACK)
        return SIM_RADIO_TX;
    if (rf_state == RF_STATE_RX)
        return SIM_RADIO_RX;
    if (rf_state == RF_STATE_RX_CALIBR || rf_state == RF_STATE_SFD_WAIT)
        return SIM_RADIO_ON;
    return SIM_RADIO_OFF;
}
/* The nRF52840 RADIO's state, as the energy plugin and the timeline see
 * it (nrf52_sim_state), from the RADIO's state observer (#102).  Stamped
 * on the node's state clock while power-state tracking is on, the one its
 * CPU and peripheral lanes use (as the CC2538's radio is); otherwise on its
 * console clock (the simulated time of the cycle the change happened at),
 * which is the same instant without the per-node monotone clamp. */
static void nrf_radio_state_observer(void *user, uint32_t state, bool receiving) {
    mixed_node_t *node = (mixed_node_t *)user;
    if (!node->env->radio_state_change) return;
    int64_t t = mote_power_states(node) ? arm_node_state_ns(node)
                                        : arm_node_console_time_ns(node);
    node->env->radio_state_change(node, nrf52_sim_state(state, receiving), t);
}

static int64_t arm_mote_instructions(const sim_mote_t *m) {
    arm_idle_look(m);
    return MOTE_IMPL(m)->plat.arm.cpu.instructions;
}
/* Current PC — for the end-of-run per-node summary (e.g. spotting a boot spin). */
static uint32_t arm_mote_program_counter(const sim_mote_t *m) {
    arm_idle_look(m);
    return MOTE_IMPL(m)->plat.arm.cpu.reg[ARM_PC];
}

/* CPU active/WFI time for the energy stream.  lpm_ns is accrued at each WFI
 * fast-forward; active = elapsed (sim_time_ns) − lpm_ns. */
static void arm_mote_cpu_power_ns(const sim_mote_t *m, int64_t *active_ns,
                                  int64_t *lpm_ns) {
    const arm_cpu_t *cpu = &MOTE_IMPL(m)->plat.arm.cpu;
    /* The time the core slept: what the WFI fast-forwards credited, less the
     * run time a wind-back at the horizon credited again (issue #76). */
    int64_t lpm = cpu->lpm_ns - cpu->lpm_rewound_ns;
    int64_t active = cpu->sim_time_ns - lpm;
    if (active < 0) active = 0;
    if (active_ns) *active_ns = active;
    if (lpm_ns)    *lpm_ns    = lpm;
}

static void arm_mote_step_until(sim_mote_t *m, int64_t target) {
    arm_idle_touch(MOTE_IMPL(m));
    arm_step_until(&MOTE_IMPL(m)->plat.arm.cpu, target);
}

static int64_t arm_mote_sync_to_time(sim_mote_t *m, int64_t sim_ns) {
    mixed_node_t *node = MOTE_IMPL(m);
    arm_idle_touch(node);
    if (sim_ns > sim_runtime_now_ns(node->env->sim))
        sim_ns = sim_runtime_now_ns(node->env->sim);
    arm_cpu_t *cpu = &node->plat.arm.cpu;
    if (cpu->dbg_halted) return 0;      /* a halted node's clock stands still */
    int64_t t_us = sim_ns / 1000LL;
    int64_t jump_us = 0;
    if (cpu->last_execute_us >= 0) {
        jump_us = t_us - cpu->last_execute_us;
        if (jump_us < 0) jump_us = 0;
    }
    double deviation = mote_clock_deviation(node);
    if (deviation != 1.0 && jump_us > 0) {
        double exact = (double)jump_us * deviation;
        jump_us = (int64_t)exact;
        cpu->step_cycle_remainder += exact - (double)jump_us;
        if (cpu->step_cycle_remainder > 1.0) {
            jump_us++;
            cpu->step_cycle_remainder -= 1.0;
        }
    }
    int64_t returned_us = arm_step_micros(cpu, jump_us, 0);
    cpu->sim_time_ns = sim_ns;
    cpu->last_execute_us = t_us;
    arm_cpu_stamp_set(cpu, t_us * 1000LL);
    returned_us = mote_unscale_hint_us(returned_us, deviation);
    return returned_us;
}

/* ARM per-byte RX clock sync: distinct unclamped pin-step-pin body (it
 * differs from the MSP430 clamped sync on purpose — do not unify). */
static void arm_mote_rx_byte_sync(sim_mote_t *m, int64_t byte_time_ns) {
    arm_idle_touch(MOTE_IMPL(m));
    arm_cpu_t *cpu = &MOTE_IMPL(m)->plat.arm.cpu;
    /* A halted node's clock stands still: neither sim_time_ns (energest
     * charges its advance as active CPU) nor the execute anchor move; the
     * release re-anchors.  The byte still lands in the radio model. */
    if (cpu->dbg_halted) return;
    int64_t t_us = byte_time_ns / 1000LL;
    int64_t jump_us = 0;
    if (cpu->last_execute_us >= 0) {
        jump_us = t_us - cpu->last_execute_us;
        if (jump_us < 0) jump_us = 0;
    }
    cpu->sim_time_ns = byte_time_ns;
    arm_step_micros(cpu, jump_us, 0);
    cpu->sim_time_ns = byte_time_ns;
    cpu->last_execute_us = t_us;
    arm_cpu_stamp_set(cpu, t_us * 1000LL);
}

/* M54: shift sim_time_ns + cycles forward by the startup delay so the sleep
 * timer shows different elapsed times per node.  Returns true — the runner's
 * node_start_ns then uses the post-shift sim_time directly (no double-add). */
static bool arm_mote_apply_startup_delay(sim_mote_t *m, int64_t delay_ns) {
    arm_idle_touch(MOTE_IMPL(m));
    arm_cpu_t *cpu = &MOTE_IMPL(m)->plat.arm.cpu;
    cpu->sim_time_ns += delay_ns;
    cpu->cycles += delay_ns * cpu->cpu_freq_hz / 1000000000LL;
    return true;
}

static int64_t arm_mote_execute(sim_mote_t *m, int64_t now_ns) {
    mixed_node_t *node = MOTE_IMPL(m);
    sim_radio_bus_t *bus = node->env->radio_bus;
    int idx = node->slot;
    /* Emulated ARM: same Cooja-style tick as MSP430 so peripheral events
     * are anchored to the scheduler's event time. */

    /* GDB stub (M37): consulted via the CPU's own back-pointer, set by the
     * gdb service at attach.  If the CPU is halted at a breakpoint, skip
     * the tick and return a +1µs wakeup so we keep checking the stub. */
    arm_cpu_t *cpu = &node->plat.arm.cpu;
    /* Stopped at a shell breakpoint/watchpoint: park the node (no wakeup
     * of its own) until `continue` schedules one; a radio byte or console
     * input still wakes it, and it parks again. */
    if (cpu->dbg_halted) {
        cpu->stopping = false;
        return INT64_MAX;
    }
    gdb_stub_t *gdb = (gdb_stub_t *)cpu->gdb_stub;
    if (gdb) {
        gdb_stub_poll(gdb);
        if (gdb->halted) {
            cpu->stopping = false;
            return now_ns + 1000LL;
        }
    }

    sim_radio_bus_set_executing(bus, idx);
    int64_t returned_us = arm_elf_mote_tick(node, now_ns);
    sim_radio_bus_set_executing(bus, -1);

    /* GDB stub: a breakpoint may have fired during the tick.  Clear the
     * cpu->stopping flag so subsequent ticks (after `continue`) can run. */
    if (gdb) {
        cpu->stopping = false;
        if (gdb->halted)
            return now_ns + 1000LL;  /* poll the stub again soon */
    }

    /* Drain any frames queued for this node (mirrors the MSP430 path). */
    if (bus->emu_rx_queue[idx].count > 0)
        sim_radio_bus_drain_rx(bus, node->env->sim, idx);

    /* Match MspMote.execute(t, 1): next normal wakeup from the
     * step_micros lead hint. */
    return mote_next_wakeup_ns(now_ns, returned_us);
}

static int64_t arm_mote_sched_hint_ns(const sim_mote_t *m, int64_t base_ns) {
    arm_idle_look(m);
    const arm_cpu_t *cpu = &MOTE_IMPL(m)->plat.arm.cpu;
    if (cpu->next_event_cycle <= cpu->cycles)
        return base_ns;
    return base_ns + arm_cycles_to_ns(
        cpu->next_event_cycle - cpu->cycles, cpu->cpu_freq_hz);
}

/* ARM: feed the console UART RX register directly.  CC2538-family boards take
 * the legacy UART RX register; Nordic boards take the UARTE EasyDMA RX ring. */
static int arm_mote_serial_input(sim_mote_t *m, const uint8_t *buf, int len) {
    arm_platform_t *plat = &MOTE_IMPL(m)->plat.arm;
    mixed_node_t *node = MOTE_IMPL(m);
    int64_t now_ns = sim_runtime_now_ns(node->env->sim);
    /* Bring the core up to now first, as a radio byte does: a core idle
     * since its last tick would otherwise take the UART interrupt at that
     * older cycle and then run the gap in one go, its transmissions all
     * stamped with the one global instant.
     * Only called between pump passes (config actions, the shell, the UI,
     * the serial bridge, Renode), while no node runs: unlike the radio
     * path, which the bus guards, it steps the core and leaves no node
     * executing, so a call while another node ran would clear that node's
     * guard. */
    assert(node->env->radio_bus->executing_node == -1);
    sim_radio_bus_set_executing(node->env->radio_bus, node->slot);
    arm_mote_rx_byte_sync(m, now_ns);
    sim_radio_bus_set_executing(node->env->radio_bus, -1);
    cc2538_soc_t     *cc   = arm_platform_cc2538(plat);
    nrf52840_soc_t   *nrf  = arm_platform_nrf52840(plat);
    nrf54l15_soc_t   *nrfl = arm_platform_nrf54l15(plat);
    cc13x2_soc_t     *cc13 = arm_platform_cc13x2(plat);
    cc2650_soc_t     *cc2650 = arm_platform_cc2650(plat);
    if (cc13)
        len = cc13x2_uart_feed_rx(cc13, buf, len);
    else if (cc2650)
        len = cc2650_uart_feed_rx(cc2650, buf, len);
    else if (cc)
        len = cc2538_uart_feed_rx(&cc->uart0, buf, len);
    else if (nrf)
        nrf_uart_feed_rx(&nrf->uart0, buf, len);
    else if (nrfl)
        nrf54l_uarte_feed_rx(nrfl, buf, len);
    /* The input raised the UART interrupt; run the core now (as the MSP430
     * path does).  A tickless OS asleep in WFI with no event queued (RIOT
     * with no timer armed) otherwise sleeps on until a radio frame happens
     * to wake it, and handles the input only then. */
    sim_schedule_mote_wakeup_if_earlier(node->env->sim, node->slot, now_ns);
    return len;
}

static void arm_mote_destroy(sim_mote_t *m) {
    arm_idle_drop(&MOTE_IMPL(m)->plat.arm.cpu, ARM_IDLE_WHY_EXTERNAL);
    arm_platform_destroy(&MOTE_IMPL(m)->plat.arm);
}
static void arm_mote_reset_time(sim_mote_t *m, int64_t now_ns) {
    arm_idle_touch(MOTE_IMPL(m));
    arm_cpu_t *cpu = &MOTE_IMPL(m)->plat.arm.cpu;
    cpu->sim_time_ns = now_ns;
    /* Split as cpu_ns_to_cycles does: now_ns * freq overflows an int64
     * past 72 s at 128 MHz, and a reboot or add from the UI gets there. */
    cpu->cycles = cpu_ns_to_cycles(now_ns, cpu->cpu_freq_hz);
}

/* GPIO input from outside: CC2538 latches the level and raises the edge
 * interrupt the firmware configured; nRF54L15 overrides IN for the pin (no
 * GPIOTE modelled); nRF52840 has no GPIO model. */
static int arm_mote_set_input_pin(sim_mote_t *m, int port, int pin, int level) {
    arm_idle_touch(MOTE_IMPL(m));
    arm_platform_t *plat = &MOTE_IMPL(m)->plat.arm;
    cc2538_soc_t   *cc   = arm_platform_cc2538(plat);
    nrf54l15_soc_t *nrfl = arm_platform_nrf54l15(plat);
    if (cc) {
        if (port < 0 || port >= CC2538_GPIO_NUM_PORTS || pin < 0 || pin > 7) return -1;
        if (level < 0) return 0;           /* release: no forced state to drop, the level stays */
        bool old = (cc->gpio.ports[port].data >> pin) & 1u;
        cc2538_gpio_set_input(&cc->gpio, port, pin, level != 0);
        if (old != (level != 0))
            cc2538_gpio_force_irq_edge(&cc->gpio, port, pin, level != 0);
        return 0;
    }
    if (nrfl) return nrf54l15_soc_set_input_pin(nrfl, port, pin, level);
    cc13x2_soc_t *c13 = arm_platform_cc13x2(plat);
    if (c13) return port == 0 ? cc13x2_soc_set_input_pin(c13, pin, level) : -1;
    cc2650_soc_t *c26 = arm_platform_cc2650(plat);
    if (c26) return port == 0 ? cc2650_soc_set_input_pin(c26, pin, level) : -1;
    return -1;
}

static int arm_mote_button_pin(const sim_mote_t *m, int *port, int *pin, bool *active_low) {
    const arm_platform_config_t *cfg = MOTE_IMPL(m)->plat.arm.config;
    if (!cfg) return -1;
    const arm_gpio_pin_t *b = &cfg->button;
    /* All-zero = not described (P0.0 active-low, the XIAO button, is not). */
    if (b->port < 0 || (b->port == 0 && b->pin == 0 && !b->active_low)) return -1;
    *port = b->port;
    *pin = b->pin;
    *active_low = b->active_low;
    return 0;
}

static void arm_mote_ui_leds(const sim_mote_t *m, uint8_t leds[3]) {
    arm_platform_t *plat = &MOTE_IMPL(m)->plat.arm;
    cc2538_soc_t *soc = arm_platform_cc2538(plat);
    if (soc) {
        /* The board's LED pins: PC0-2 on the CC2538DK, PC4/6/7 on the
         * OpenMote, PD5/4/3 on the Firefly. */
        const arm_platform_config_t *cfg = plat->config;
        for (int i = 0; i < 3; i++) {
            const arm_gpio_pin_t *led = &cfg->leds[i];
            uint32_t data = led->port < CC2538_GPIO_NUM_PORTS ? soc->gpio.ports[led->port].data : 0;
            leds[i] = (uint8_t)(((data >> led->pin) & 1u) ^ (led->active_low ? 1u : 0u));
        }
        return;
    }
    cc13x2_soc_t *c13 = arm_platform_cc13x2(plat);
    if (c13) {
        const arm_platform_config_t *cfg = plat->config;
        for (int i = 0; i < 3; i++) {
            const arm_gpio_pin_t *led = &cfg->leds[i];
            bool present = led->pin || led->active_low;
            leds[i] = present ? (uint8_t)((c13->gpio.dout >> led->pin) & 1u) : 0;
        }
        return;
    }
    cc2650_soc_t *c26 = arm_platform_cc2650(plat);
    if (c26) {
        const arm_platform_config_t *cfg = plat->config;
        for (int i = 0; i < 3; i++) {
            const arm_gpio_pin_t *led = &cfg->leds[i];
            bool present = led->pin || led->active_low;
            leds[i] = present ? (uint8_t)((c26->gpio.dout >> led->pin) & 1u) : 0;
        }
        return;
    }
    nrf54l15_soc_t *nl = arm_platform_nrf54l15(plat);
    if (nl) {
        /* Board wiring comes from the platform config (DK: LED1 = P2.9
         * driven by the FLPR demo, LED2 = P1.10 by the M33; XIAO: the
         * single user LED on P2.0). Raw GPIO OUT level, no polarity
         * inversion, matching the historical DK readout. */
        const arm_platform_config_t *cfg = plat->config;
        for (int i = 0; i < 3; i++) {
            const arm_gpio_pin_t *led = &cfg->leds[i];
            bool present = led->port || led->pin || led->active_low;
            leds[i] = 0;
            if (present && led->port < 3 && led->pin < 32)
                leds[i] = (nl->gpio[led->port].out >> led->pin) & 1;
        }
    }
}

/* End-of-run per-node diagnostics. Only the TrustZone-M section exists for
 * ARM motes: the world-transition counters silicon cannot expose. Silent
 * on SoCs without the security extension so non-TZ output is unchanged. */
static void arm_mote_dump_diagnostics(const sim_mote_t *m, int section) {
    if (section != SIM_MOTE_DIAG_TRUSTZONE) return;
    const arm_cpu_t *cpu = &MOTE_IMPL(m)->plat.arm.cpu;
    if (!cpu->tz_enabled) return;
    printf("    TrustZone: sg=%llu bxns=%llu secure-exceptions=%llu state=%s\n",
           (unsigned long long)cpu->tz_sg_count,
           (unsigned long long)cpu->tz_bxns_count,
           (unsigned long long)cpu->tz_secexc_count,
           cpu->secure ? "Secure" : "Non-secure");
}

static void *arm_mote_get_interface(sim_mote_t *m, int iface) {
    if (iface == SIM_MOTE_IFACE_ARM_CPU) {
        /* The caller may read or write anything (shell, overlays, GDB). */
        arm_idle_touch(MOTE_IMPL(m));
        return &MOTE_IMPL(m)->plat.arm.cpu;
    }
    return NULL;
}

const sim_mote_ops_t arm_elf_mote_ops = {
    .kind            = "ARM",
    .sim_time_ns     = arm_mote_sim_time_ns,
    .cycles          = arm_mote_cycles,
    .freq_hz         = arm_mote_freq_hz,
    .instructions    = arm_mote_instructions,
    .execute         = arm_mote_execute,
    .step_until      = arm_mote_step_until,
    .sched_hint_ns   = arm_mote_sched_hint_ns,
    .sync_to_time    = arm_mote_sync_to_time,
    .serial_input    = arm_mote_serial_input,
    .destroy         = arm_mote_destroy,
    .reset_time      = arm_mote_reset_time,
    .ui_radio_state  = NULL, /* CC2538 pushes state via async callback */
    .ui_leds         = arm_mote_ui_leds,
    .set_input_pin   = arm_mote_set_input_pin,
    .button_pin      = arm_mote_button_pin,
    .dump_diagnostics = arm_mote_dump_diagnostics,
    .get_interface   = arm_mote_get_interface,
    .receive_frame   = NULL, /* per-byte / staged delivery */
    .rx_byte_sync    = arm_mote_rx_byte_sync,
    .rx_pre_sync     = NULL, /* MSP430-only pre-sync tick */
    .apply_startup_delay = arm_mote_apply_startup_delay,
    .cpu_power_ns    = arm_mote_cpu_power_ns,
    .power_resync    = arm_mote_power_resync,
    .program_counter = arm_mote_program_counter,
    .console_time_ns = arm_mote_console_time_ns,
};
