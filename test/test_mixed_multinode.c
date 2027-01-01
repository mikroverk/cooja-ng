/*
 * Mixed-platform multi-node simulation test
 *
 * Runs MSP430 (Tmote Sky / CC2420), ARM (CC2538DK / RF Core), native
 * Cooja motes, and JavaScript application motes in the same simulation.
 * All radios use wire-compatible 802.15.4 frames (4x0x00 preamble + 0x7A
 * SFD + length + payload), enabling cross-platform Contiki-NG networking
 * (RPL, nullnet, etc.).
 *
 * Node type is auto-detected from firmware file extension:
 *   .sky      -> MSP430 (Tmote Sky)
 *   .cc2538dk -> ARM (CC2538DK)
 *   .cooja    -> Native (Cooja mote via dlopen)
 *   .js       -> JavaScript application mote (QuickJS)
 */
/* Phase 10 M61: the runner is a frontend — it includes NO chip headers.
 * The emulated CPU/chip types and ops live behind the mote vtable
 * (src/motes/) and the per-kind modules.  native_node.h / js_node.h stay:
 * the host-process (native Cooja / JS) scheduling policy is runner-side
 * (the §3.22 bucket-C deferral) and they are node-impl headers, not chip
 * headers. */
#include "native_node.h"
#include "js_node.h"
#include "sim_config.h"
#include "csim_version.h"
#include "radio_medium.h"
#include "radio_trace.h"
#include "ws_server.h"
#include "sim_state.h"
#include "websocket_ui_service.h"
#include "sim_control.h"
#include "shell_service.h"
#include "shell_parse.h"
#include "timeline.h"
#include "timeline_service.h"
#include "packet_analyzer.h"
#include "cJSON.h"
#include "js_test_engine.h"
#include "json_test_service.h"
#include "js_test_service.h"
#include "gdb_service.h"
#include "sim_event_queue.h"
#include "sim_runtime.h"
#include "sim_board.h"
#include "sim_registry.h"
#include "sim_serial_bridge.h"
#include "renode_cosim_service.h"
#include "sim_external_command.h"
#include "sim_radio_bus.h"
#include "sim_plugin.h"
#include "gdb_stub.h"
#include "pcap_writer.h"
#include "pcap_service.h"
#include "json_export_service.h"
#include "metrics_service.h"
#include "run_dir.h"
#include "progress_service.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>

#include "sim_limits.h"
#define MAX_NODES SIM_MAX_NODES
#define TIME_STEP_NS      1000000LL  /* 1ms in nanoseconds */
#define DEFAULT_SIM_MS    20000      /* 20 seconds of simulated time */
#define MS_TO_NS          1000000LL

/* node_type_t / mixed_node_t / rf_listener_ctx_t / sim_mote_env_t live
 * in src/motes/mote_impl.h (Phase 4, M18) — shared with the per-kind
 * mote modules. */
#include <sys/stat.h>
#include "mote_impl.h"

/* M61: the TSCH-ACK trace fetches a node's CC2420 via get_interface and passes
 * the handle to the chip's state-name accessor — it never dereferences it, so
 * an opaque forward declaration keeps cc2420.h out of the runner. */
typedef struct cc2420 cc2420_t;
extern const char *cc2420_state_name(const cc2420_t *r);

/* rf_buffer_t / tx_frame_asm_t / tx_frame_capture_t live in sim_radio_bus.h (M9.1) */

/* tx frame assembler (sim_radio_bus_asm_feed/reset) lives in
 * src/sim/sim_radio_bus.c (M9.4) */

/* emu_rx_frame_t / emu_rx_queue_t live in sim_radio_bus.h (M9.1) */

static mixed_node_t nodes[MAX_NODES];
/* Kernel-facing mote objects (Phase 2, M11) — one per slot, bound to
 * nodes[] by register_node_mote().  Adapter tables live further down. */
static sim_mote_t mote_store[MAX_NODES];
/* MOTE_IMPL lives in mote_impl.h (M19); MOTE_IDX is runner-only —
 * module code uses MOTE_IMPL(m)->slot instead. */
#define MOTE_IDX(m)  ((int)(MOTE_IMPL(m) - nodes))
/* The "currently-executing node" guard moved onto the bus
 * (radio_bus.executing_node, M26); set via sim_radio_bus_set_executing
 * around CPU steps, read by the bus's synchronous RX delivery. */

/* M55: the MSP430 PC-trace debug instrumentation (cc2420_transmit / TSCH
 * EB-process / queue-add counters) moved into src/motes/msp430_elf_mote.c —
 * the runner installs it type-blind and reads the counts via getters. */
static int num_nodes = 0;
/* Set once a native node has been initialized, never cleared: the wakeup
 * path skips its per-native loops until then.  Conservative on removal —
 * a run that has had a native keeps paying for the loops — so it can never
 * skip work that matters. */
static bool have_native = false;
static int verbose = 1;

/* Set by the cngsim frontend before it calls run_mixed_multinode_test()
 * (src/cli/cngsim.c); test_runner leaves both off, so its runs and output
 * are unchanged.  enter_resumes: while paused, a line on stdin resumes
 * (the "press Enter to start" of a paused --ui run; not with the shell,
 * which owns stdin).  pause_at_end: a --ui run pauses once at the end of
 * its duration instead of running on until Ctrl-C. */
int csim_cli_enter_resumes = 0;
int csim_cli_pause_at_end = 0;
int csim_cli_hold_verdict = 0;
/* Set from cngsim's SIGINT handler: end the run the normal way (reports,
 * verdict, --save-config) at the next loop turn. */
volatile sig_atomic_t csim_cli_stop = 0;
/* Read back by cngsim after the run, for its verdict line: how far the
 * simulation got (the "Simulated time" line reports the requested duration)
 * and how much of the wall-clock time was spent paused. */
int64_t csim_cli_simulated_ns = 0;
double csim_cli_paused_ms = 0.0;
/* The run reached its end — the duration, or checks that decided it — so a
 * Ctrl-C after that is how a --ui run is closed, not an interruption. */
int csim_cli_run_complete = 0;
/* One pause at the end and one verdict hold per run: reset at a restart. */
static bool cli_end_paused = false;
static bool cli_verdict_held = false;

/* With hold_verdict set (a cngsim --ui run), the checks deciding the run do
 * not end it either: the browser would lose its simulation the moment the
 * last step passed.  Say so once and pause; Play runs on, and the verdict
 * is reported (and sets the exit code) when the run ends.  True = keep
 * going.  Defined below the services it uses. */
static bool cli_hold_after_verdict(int64_t sim_ns, int result);
/* M9.2: RF routing state lives in the kernel-owned radio bus.  The
 * aliases keep call sites unchanged until the dispatch functions
 * migrate into the bus (M9.3/9.4). */
static sim_radio_bus_t radio_bus;

/* Phase 8 (§3.21): the static built-in registry — the single lookup surface
 * for boards, mote kinds, and services.  Populated once in
 * run_mixed_multinode_test after sim_runtime_init; the runner's board/kind/
 * service lookups route through it (M46–M50). */
static sim_registry_t g_registry;
#define rf_pending    (radio_bus.rf_pending)
#define tx_asm        (radio_bus.tx_asm)
#define tx_cap        (radio_bus.tx_cap)
#define emu_rx_queue  (radio_bus.emu_rx_queue)
#define emu_rx_end_ns (radio_bus.emu_rx_end_ns)
static int rf_byte_count = 0;
static int uart_byte_count = 0;

/* Simulation kernel container — Phase 1 of the refactor (see
 * docs/design/refactor-plan.md §3.15).  This bundles the unified event queue,
 * the radio medium, and the current simulation time that were previously
 * three separate file-scope globals.
 *
 * Milestone 1: introduce the container, alias the legacy globals.
 * Milestone 2 (this commit): readers go through sim_runtime_now_ns(&sim_rt);
 *   the `current_sim_ns` alias is gone.  Writers use `sim_rt.now_ns = X`
 *   directly until milestone 3 introduces scheduling wrappers.
 * Subsequent milestones migrate sim_eq_* / radio_medium accesses onto
 * sim_schedule_* / radio bus APIs and drop the remaining aliases. */
static sim_runtime_t sim_rt;
#define sim_eq          (sim_rt.event_queue)
#define radio_medium    (sim_rt.radio_medium)

/* CSIM_TRACE_RADIO (src/common/radio_trace.c): the medium and the chips
 * write to it too; the runner installs the kernel clock for its t= stamp. */
#define RTRACE(fmt, ...) do { \
    if (csim_radio_trace_enabled()) \
        csim_radio_trace(fmt, ##__VA_ARGS__); \
} while (0)

static int64_t radio_trace_clock(void *user) {
    return sim_runtime_now_ns((const sim_runtime_t *)user);
}

/* Optional pcap capture — opened by --pcap PATH, captures every TX frame
 * once at the on-air timestamp.  M33: state + lifecycle live in the pcap
 * service (src/services/pcap_service.c); the runner feeds it the MAC bytes
 * from the radio-bus frame_observed hook. */
static pcap_service_t pcap_svc = { 0 };
/* Evidence of a run (--run-dir): the run directory and its events.ndjson
 * exporter.  Both inert unless --run-dir was given. */
static run_dir_t g_run_dir;
static json_export_service_t json_export_svc;
static bool g_cpu_events;   /* --cpu-events: write cpu transitions as events */
/* Log-convention metrics (test.metrics) for result.json; inert without --run-dir. */
static metrics_service_t metrics_svc;

/* Statistics counters */
static int stat_rf_frames = 0;       /* total TX frames (all node types) */
/* The five emu-RX delivery counters moved to radio_bus.stats (M26);
 * the three native/JS frame counters (frame_queued / frame_queue_full /
 * frame_collided) moved there too (M28). */
static bool channels_dirty = false;
static uint64_t stat_msp_byte_push[MAX_NODES];
static uint64_t stat_msp_byte_pop[MAX_NODES];
static uint64_t stat_msp_byte_push_2_to_1 = 0;
static uint64_t stat_msp_byte_pop_2_to_1 = 0;
static int trace_tsch_ack = -1;
static int trace_tsch_ack_lines = 0;
#define TRACE_TSCH_ACK_START_NS 12000000000LL
#define TRACE_TSCH_ACK_END_NS   16000000000LL
#define TRACE_TSCH_ACK_MAX_LINES 2000

static bool trace_tsch_ack_enabled(void) {
    if (trace_tsch_ack < 0) {
        const char *env = getenv("CSIM_TRACE_TSCH_ACK");
        trace_tsch_ack = (env && env[0] && strcmp(env, "0") != 0) ? 1 : 0;
    }
    return trace_tsch_ack != 0;
}

/* M56: cc2420_state_str moved behind the chip as cc2420_state_name(cc) so the
 * trace below stays type-blind without naming the cc2420_radio_state_t enum. */

static void trace_tsch_ack_log(const char *fmt, ...) {
    if (!trace_tsch_ack_enabled() || trace_tsch_ack_lines >= TRACE_TSCH_ACK_MAX_LINES ||
        sim_runtime_now_ns(&sim_rt) < TRACE_TSCH_ACK_START_NS ||
        sim_runtime_now_ns(&sim_rt) > TRACE_TSCH_ACK_END_NS)
        return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "  [TRACE] %7.3f ", (double)sim_runtime_now_ns(&sim_rt) / 1e9);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    trace_tsch_ack_lines++;
}

/* Per-node last TX timestamp for UI communication arrows */
static int64_t node_last_tx_ns[MAX_NODES];

/* Per-node start time: node is inactive (no step, no RF) until sim_ns >= start_ns */
static int64_t node_start_ns[MAX_NODES];  /* 0 = start immediately */

static inline int node_active(int idx) {
    return sim_runtime_now_ns(&sim_rt) >= node_start_ns[idx];
}

/* --- WebSocket UI (M39: ws_server + console + flags + serialization live
 * in the websocket_ui service; the runner keeps the loop control + pacing
 * + node_states[] the RF path also writes, feeding the service through
 * stored pointers). --- */
static websocket_ui_service_t ui_svc;

/* Command shell / script engine (docs/shell.md).  Active only with
 * --shell or --script; when active it owns the per-line console print. */
static shell_service_t shell_svc;

/* --- Serial socket (TCP bridge for border-router tests) ---
 *
 * Milestone 8.1: socket + ring-buffer plumbing lives in the
 * sim_serial_bridge kernel service.  The runner keeps the bridged-node
 * index (the inject callback is mote-type-specific until the Phase 2
 * mote vtable lands) and the external-command management (milestone
 * 8.2's external_command_service). */
static sim_serial_bridge_t serial_bridge;

/* Renode co-simulation (csim as clock slave, --renode).  When a master is
 * attached it supplies the loop's horizon in place of the runner's own
 * computation; with no --renode nothing below is touched, so the default
 * path stays byte-identical.  See docs/design/renode-cosim-plan.md. */
static renode_cosim_service_t renode_svc;
static int renode_requested = 0;
static uint64_t renode_freq_override = 0;   /* --renode-freq, applied last */
static int ss_node_idx = -1;     /* index of the bridged node */

/* External test-driver process + COOJA.testlog tee — milestone 8.2
 * service (sim_external_command).  The testlog tee rides the
 * SIM_OBS_MOTE_LOG_LINE observer stream. */
static sim_external_command_t external_cmd;

/* --- Timeline and packet analyzer state --- */
/* M32: the timeline data + its observer consumer live in the timeline
 * service (src/services/timeline_service.c).  The runner still writes a
 * few chip/UI-state-poll events into timeline_svc.tl directly
 * (mixed_rf_state_handler, update_radio_state) and the UI broadcast reads
 * it for CBOR deltas — those move to the UI service in M39. */
static timeline_service_t timeline_svc;
static sim_node_state_t node_states[MAX_NODES];
static sim_node_state_t prev_node_states[MAX_NODES]; /* previous delta state for change detection */
/* The radio state last reported on the observer stream, per node.  Kept
 * apart from node_states[].radio_state, which the UI's own paths also set
 * (a frame's end shows the radio back ON): an energy service's view must
 * not depend on whether a web UI or a recording is watching.  Without
 * either, the two never differ. */
static sim_radio_state_t obs_radio_state[MAX_NODES];
static int64_t prev_last_tx_ns[MAX_NODES];           /* previous TX timestamps for change detection */
/* "suppress chip state callbacks during synchronous delivery" moved to
 * radio_bus.in_delivery (M27). */

/* (timeline_observer_cb moved to src/services/timeline_service.c — M32.
 * The runner still emits the observer events through the emit_*_obs
 * helpers below; the host fan-out delivers them to the service.) */

/* Helpers to keep the call-site changes one-liners and visually close to the
 * legacy tl_*_event() forms they replace. */
static inline void emit_radio_obs(int mote_index, int64_t time_ns,
                                   sim_observer_kind_t kind) {
    sim_observer_event_t ev = { .kind = kind, .time_ns = time_ns,
                                .mote_index = mote_index, .radio_idx = 0 };
    sim_runtime_emit(&sim_rt, &ev);
}
/* A transmitted frame on record: the MAC frame (FCS included) and its
 * channel.  The frame is only known once it is complete, so the event is
 * stamped with the end of the frame — which keeps a node's events in time
 * order — and carries the accurate start in u.radio.start_ns.  Only the
 * events.ndjson exporter reads these fields. */
static inline void emit_tx_obs(int mote_index, int64_t start_ns, int64_t end_ns,
                               int channel, const uint8_t *mac, int mac_len) {
    sim_observer_event_t ev = { .kind = SIM_OBS_RADIO_TX_END, .time_ns = end_ns,
                                .mote_index = mote_index, .radio_idx = 0 };
    ev.u.radio.start_ns = start_ns;
    ev.u.radio.data = mac;
    ev.u.radio.len = mac_len;
    ev.u.radio.channel = channel;
    sim_runtime_emit(&sim_rt, &ev);
}
static inline void emit_frame_obs(int mote_index, int64_t time_ns,
                                   bool is_tx, const char *summary,
                                   const uint8_t *bytes, int bytes_len) {
    sim_observer_event_t ev = { .kind = SIM_OBS_PACKET_FRAME, .time_ns = time_ns,
                                .mote_index = mote_index, .radio_idx = 0 };
    ev.u.frame.is_tx = is_tx;
    ev.u.frame.summary = summary;
    ev.u.frame.bytes = bytes;
    ev.u.frame.bytes_len = bytes_len;
    sim_runtime_emit(&sim_rt, &ev);
}
static inline void emit_led_obs(int mote_index, int64_t time_ns,
                                 int led_index, bool on) {
    sim_observer_event_t ev = { .kind = SIM_OBS_LED_CHANGED, .time_ns = time_ns,
                                .mote_index = mote_index, .radio_idx = -1 };
    ev.u.led.led_index = led_index;
    ev.u.led.on = on;
    sim_runtime_emit(&sim_rt, &ev);
}
/* A node leaving its slot (removed, or about to reboot) or one booted into
 * it (rebooted, added) while the run goes on, so a service that keeps
 * per-node state (an overlay's packet view) forgets the old node.  Not
 * emitted for the configured nodes' boot at the start of a run or a
 * restart: services learn of a restart through on_restart. */
static inline void emit_mote_obs(int mote_index, sim_observer_kind_t kind) {
    /* The slot's radio is off either way (gone, or a new chip in its reset
     * state, the state an energy service starts its radio lane in): the
     * new life's first report is a change, never swallowed as a repeat of
     * the old life's last. */
    obs_radio_state[mote_index] = SIM_RADIO_OFF;
    node_states[mote_index].radio_state = SIM_RADIO_OFF;
    sim_observer_event_t ev = { .kind = kind, .time_ns = sim_runtime_now_ns(&sim_rt),
                                .mote_index = mote_index, .radio_idx = -1 };
    ev.u.mote.node_id = nodes[mote_index].id;   /* events.ndjson keys on it */
    sim_runtime_emit(&sim_rt, &ev);
}
/* Emit a radio-state transition (OFF/ON/TX/RX/INTF) onto the observer stream
 * so a duty-cycle / energy service can accumulate time-in-state.  Only called
 * while radio-state tracking is on; carries the sim_radio_state_t value. */
static inline void emit_radio_state_obs(int mote_index, int64_t time_ns,
                                        sim_radio_state_t state) {
    sim_observer_event_t ev = { .kind = SIM_OBS_RADIO_STATE, .time_ns = time_ns,
                                .mote_index = mote_index, .radio_idx = -1 };
    ev.u.radio_state.state = (int)state;
    sim_runtime_emit(&sim_rt, &ev);
}
/* Report a radio state on the observer stream if it differs from the last
 * one reported for this node (obs_radio_state). */
static void report_radio_state(int mote_index, int64_t time_ns,
                               sim_radio_state_t state) {
    if (state == obs_radio_state[mote_index]) return;
    obs_radio_state[mote_index] = state;
    emit_radio_state_obs(mote_index, time_ns, state);
}
/* Emit a per-mote CPU power-time snapshot (cumulative active/LPM ns) for an
 * energy service.  Called once per mote at end-of-run; totals are exact. */
static inline void emit_cpu_state_obs(int mote_index, int64_t time_ns,
                                      int64_t active_ns, int64_t lpm_ns) {
    sim_observer_event_t ev = { .kind = SIM_OBS_CPU_STATE, .time_ns = time_ns,
                                .mote_index = mote_index, .radio_idx = -1 };
    ev.u.cpu.active_ns = active_ns;
    ev.u.cpu.lpm_ns = lpm_ns;
    sim_runtime_emit(&sim_rt, &ev);
}

/* RF state change callback — fires during CPU step for real-time timeline tracking.
 * TX and RX events are handled by explicit timeline events in the TX/delivery
 * handlers (with proper frame duration). This callback handles radio ON/OFF
 * transitions (ISRXON, ISRFOFF, tx_done return-to-RX). */
static void mixed_rf_state_handler(void *user_data, int old_state, int new_state) {
    if ((!ui_service_observing(&ui_svc) &&
         !sim_runtime_radio_state_tracking(&sim_rt)) || radio_bus.in_delivery)
        return;
    mixed_node_t *node = (mixed_node_t *)user_data;
    int idx = (int)(node - nodes);

    /* M61: the cc2538 RF_STATE_* classification lives in the ARM module so the
     * runner needs no chip header for it. */
    sim_radio_state_t sim_state =
        (sim_radio_state_t)arm_elf_mote_rf_sim_state(new_state);

    /* Use CPU cycles for accurate intra-step timing (M53: computed in
     * the ARM module so the runner needs no chip header). */
    int64_t ts = arm_elf_mote_now_ns(&mote_store[idx]);
    /* The power-state stream (energest) stamps with the node's state clock,
     * the one its CPU transitions use; the timeline keeps the raw form. */
    int64_t ets = sim_runtime_power_states(&sim_rt)
                      ? arm_elf_mote_state_ns(node) : ts;

    /* Skip TX/RX timeline events — explicit timeline events handle those with
     * proper frame duration.  The energy stream still wants every transition. */
    if (sim_state == SIM_RADIO_TX || sim_state == SIM_RADIO_RX) {
        node_states[idx].radio_state = sim_state;
        report_radio_state(idx, ets, sim_state);
        return;
    }

    if (sim_state != node_states[idx].radio_state) {
        node_states[idx].radio_state = sim_state;
        if (ui_service_observing(&ui_svc)) {
            tl_event_type_t etype =
                (sim_state == SIM_RADIO_ON) ? TL_RADIO_ON : TL_RADIO_OFF;
            tl_radio_event(&timeline_svc.tl, node->id, ts, etype);
        }
    }
    report_radio_state(idx, ets, sim_state);
}

/* Exact radio state from a mote's chip funnel: already a sim_radio_state_t
 * and stamped by the mote (its state clock under power-state tracking).
 * Same consumers as the cc2538 path above — the UI timeline and the
 * observer stream.  The nRF52840 reports here always (#102: its timeline
 * and the energy plugin had nothing else); the Sky's CC2420 and the
 * nRF54L15 only under power-state tracking, and the per-slice poll below
 * skips a mote that reports this way only then. */
/* A node booting (init_node: the boot runs the firmware to main on a clock
 * that is not yet the run's) reports no power states; power_resync_node
 * reports them all once it is in its slot. */
static bool power_booting;
static void mixed_radio_state_handler(void *user_data, int sim_state, int64_t t_ns) {
    if (radio_bus.in_delivery) return;
    if (sim_runtime_power_states(&sim_rt) ? power_booting
                                          : (!ui_service_observing(&ui_svc) &&
                                             !sim_runtime_radio_state_tracking(&sim_rt)))
        return;
    mixed_node_t *node = (mixed_node_t *)user_data;
    int idx = (int)(node - nodes);
    sim_radio_state_t state = (sim_radio_state_t)sim_state;
    if (state != node_states[idx].radio_state) {
        node_states[idx].radio_state = state;
        if (ui_service_observing(&ui_svc) &&
            state != SIM_RADIO_TX && state != SIM_RADIO_RX) {
            tl_event_type_t etype =
                (state == SIM_RADIO_ON) ? TL_RADIO_ON : TL_RADIO_OFF;
            tl_radio_event(&timeline_svc.tl, node->id, t_ns, etype);
        }
    }
    report_radio_state(idx, t_ns, state);
}
/* CPU power-mode transition, stamped by the mote (power-state tracking). */
static void mixed_cpu_state_handler(void *user_data, int mode, int64_t t_ns,
                                    int64_t core_lpm_ns) {
    if (!sim_runtime_power_states(&sim_rt) || power_booting) return;
    mixed_node_t *node = (mixed_node_t *)user_data;
    sim_observer_event_t ev = { .kind = SIM_OBS_CPU_TRANSITION, .time_ns = t_ns,
                                .mote_index = (int)(node - nodes), .radio_idx = -1 };
    ev.u.cpu_mode.mode = mode;
    ev.u.cpu_mode.core_lpm_ns = core_lpm_ns;
    sim_runtime_emit(&sim_rt, &ev);
}
/* A peripheral lane changed (an LED, a timer, a clock gate), stamped by
 * the mote (power-state tracking). */
static void mixed_component_state_handler(void *user_data, int kind, int index,
                                          int state, const char *name,
                                          int64_t t_ns) {
    if (!sim_runtime_power_states(&sim_rt) || power_booting) return;
    mixed_node_t *node = (mixed_node_t *)user_data;
    sim_observer_event_t ev = { .kind = SIM_OBS_COMPONENT_STATE, .time_ns = t_ns,
                                .mote_index = (int)(node - nodes), .radio_idx = -1 };
    ev.u.component.kind = kind;
    ev.u.component.index = index;
    ev.u.component.state = state;
    ev.u.component.name = name;
    sim_runtime_emit(&sim_rt, &ev);
}
/* Power-state tracking starts for a node (the run starts, or it boots into
 * its slot during the run): its lanes' current states, stamped at its
 * start gate, or now for a gate already open (a node added or rebooted
 * mid-run: called once ctl_start has opened its gate at now).  A removed
 * slot (gate at INT64_MAX) reports nothing. */
static void power_resync_node(int idx) {
    if (!sim_runtime_power_states(&sim_rt)) return;
    sim_mote_t *m = &mote_store[idx];
    if (!m->ops || !m->ops->power_resync || node_start_ns[idx] == INT64_MAX) return;
    int64_t now = sim_runtime_now_ns(&sim_rt);
    m->ops->power_resync(m, node_start_ns[idx] > now ? node_start_ns[idx] : now);
}
/* A frame's air time as the bus timed it (power-state tracking). */
static void emit_airtime_obs(int mote_index, int64_t start_ns, int64_t end_ns,
                             int psdu_len, int air_bytes, int64_t byte_ns,
                             bool is_ack) {
    sim_observer_event_t ev = { .kind = SIM_OBS_RADIO_AIRTIME, .time_ns = end_ns,
                                .mote_index = mote_index, .radio_idx = 0 };
    ev.u.airtime.start_ns = start_ns;
    ev.u.airtime.byte_ns = byte_ns;
    ev.u.airtime.psdu_len = psdu_len;
    ev.u.airtime.air_bytes = air_bytes;
    ev.u.airtime.is_ack = is_ack;
    sim_runtime_emit(&sim_rt, &ev);
}

/* Track per-node radio state for timeline events */
static void update_radio_state(int idx) {
    /* M16: poll the mote's ui_radio_state op.  NULL op = this mote kind
     * is not state-polled (CC2538 pushes through an async callback;
     * natives/JS have no chip model to sample).  A mote whose chip funnel
     * reports exact transitions is not polled while power-state tracking
     * is on: the poll would stamp a change with the slice time. */
    const sim_mote_t *m = &mote_store[idx];
    if (!m->ops->ui_radio_state ||
        (nodes[idx].radio_state_pushed && sim_runtime_power_states(&sim_rt)))
        return;
    sim_radio_state_t new_state =
        (sim_radio_state_t)m->ops->ui_radio_state(m);
    if (new_state != node_states[idx].radio_state) {
        node_states[idx].radio_state = new_state;
        int64_t ts = sim_runtime_now_ns(&sim_rt);
        if (ui_service_observing(&ui_svc)) {
            tl_event_type_t etype;
            switch (new_state) {
            case SIM_RADIO_TX:   etype = TL_RADIO_TX;   break;
            case SIM_RADIO_RX:   etype = TL_RADIO_RX;   break;
            case SIM_RADIO_ON:   etype = TL_RADIO_ON;   break;
            case SIM_RADIO_INTF: etype = TL_RADIO_INTF; break;
            default:             etype = TL_RADIO_OFF;   break;
            }
            tl_radio_event(&timeline_svc.tl, nodes[idx].id, ts, etype);
        }
    }
    report_radio_state(idx, sim_runtime_now_ns(&sim_rt), new_state);
}

/* Track LED state changes (M16: ui_leds op; platform mapping lives in
 * the adapters — Tmote Sky P5.4-6, the ARM boards' configured pins).  NULL op = no
 * observable LEDs for this mote kind. */
static void update_led_state(int idx) {
    const sim_mote_t *m = &mote_store[idx];
    if (!m->ops->ui_leds)
        return;
    uint8_t leds[SIM_MAX_LEDS] = {0, 0, 0};
    m->ops->ui_leds(m, leds);
    for (int l = 0; l < SIM_MAX_LEDS; l++) {
        if (leds[l] != node_states[idx].led[l]) {
            node_states[idx].led[l] = leds[l];
            if (ui_service_observing(&ui_svc) || json_export_is_open(&json_export_svc))
                emit_led_obs(idx, sim_runtime_now_ns(&sim_rt), l, leds[l] ? true : false);
        }
    }
}

/* M39: ui_message_handler + ui_add_console_line moved to the websocket_ui
 * service.  The "move" command (and pause/play/speed) now go through the
 * sim_control API — see the ctl_* adapters below reboot_node(); the service
 * supplies the other per-node scalars via ui_describe_node. */

/* --- Test scripting state --- */

/* M35: the JSON step/validator/fail_on checker + per-run state live in the
 * json_test service (src/services/json_test_service.c).  The JS engine
 * pointer stays here until M36. */
static json_test_service_t json_test_svc;
/* M36: both test engines consume console lines through the host fan-out
 * now — json_test (M35) and js_test (this milestone) each as a service
 * on_event.  The runner's dedicated test_engine_observer is gone; the JS
 * engine's lifecycle/drain/results stay runner-side around js_test_svc. */
static js_test_service_t js_test_svc;

static double get_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

/* The pump's interrupt poll (sim_runtime_set_interrupt_poll): ends a pump
 * call early for the run loop's own --wall-timeout and Ctrl-C checks.  A
 * pump call that never reaches its horizon (time stopped at one instant
 * below the same-instant guard's limit, or a single slice that runs long)
 * would otherwise never get back to them.  Only decides when the pump
 * returns; never touches the simulation. */
static double pump_wall_deadline_ms;    /* 0 = no --wall-timeout */
static bool pump_interrupt(void *user) {
    (void)user;
    if (csim_cli_stop) return true;
    return pump_wall_deadline_ms > 0 && get_time_ms() >= pump_wall_deadline_ms;
}

/* --wall-timeout VALUE.  A bare number is SECONDS here — a wall-clock
 * bound like timeout(1)'s, and the form agent-sim-protocol writes
 * (`--wall-timeout 600`).  Every other duration in the shell keeps the
 * shell's rule (a bare number is ms); with a unit (500ms, 2m, 1.5s) both
 * agree.  0 = no bound.  Returns 0, or -1 for anything that is not a
 * non-negative duration. */
static int parse_wall_timeout(const char *v, double *out_ms) {
    if (!v || !*v || *v == '-' || *v == '+') return -1;
    char *end = NULL;
    errno = 0;
    double secs = strtod(v, &end);
    if (end != v && !*end) {
        if (errno || isnan(secs) || isinf(secs) || secs < 0) return -1;
        *out_ms = secs * 1000.0;
        return 0;
    }
    int64_t ns;
    if (shell_parse_duration(v, &ns) != 0) return -1;
    *out_ms = (double)ns / 1e6;
    return 0;
}

/* CSIM_PHASE_TIMING=1 enables the step-vs-kernel wall-time breakdown at the
 * end of a run.  Off by default: it needs two clock reads per event-pump
 * iteration, which profiled at 7.0% of self time on an ARM workload. */
static int env_flag_on(const char *name, int *cache) {
    if (*cache < 0) { const char *e = getenv(name); *cache = (e && *e == '1'); }
    return *cache;
}
static int phase_timing_on(void) {
    static int v = -1;
    return env_flag_on("CSIM_PHASE_TIMING", &v);
}

/* CSIM_PC_TRACE=1 installs the MSP430 PC-trace instrumentation (firmware
 * cc2420_transmit / TSCH EB-process / queue-add counters).  Off by default:
 * with it on, the interpreter calls the hook for every instruction in
 * [0x3d00, 0x10000) on every MSP430 node; off, the loop keeps only the NULL
 * test of the hook pointer. */
static int pc_trace_on(void) {
    static int v = -1;
    return env_flag_on("CSIM_PC_TRACE", &v);
}

/* ============================================================
 * Mote vtable adapters — Phase 2 milestone 11 (§3.16).
 *
 * The MSP430/ARM adapter tables (msp430_elf_mote_ops / arm_elf_mote_ops)
 * and their bodies moved to src/motes/{msp430,arm}_elf_mote.c in M38, once
 * their radio-bus and GDB dependencies cleared (Phase 5 / M37).  The
 * mote-kind registry wires every kind's ops directly now; the runner only
 * keeps a few mote_store[] convenience peeks.
 * ============================================================ */

/* Convenience: the mote's CC2420, or NULL for non-Sky motes (debug
 * traces + per-byte stats branch on this instead of node type). */
static inline cc2420_t *mote_cc2420(int idx) {
    sim_mote_t *m = &mote_store[idx];
    return (cc2420_t *)m->ops->get_interface(m, SIM_MOTE_IFACE_CC2420);
}

/* All four kinds' mote ops live in their src/motes modules
 * (MSP430/ARM moved in M38); init_node wires them via the kind registry. */

/* Bind mote_store[idx] to nodes[idx] and register it with the kernel.
 * Called from init_node() right after the node's type is set, so the
 * accessors below work during platform init and for rebooted /
 * dynamically added motes.  Ops come from the kind-registry row
 * (M23) — the MSP430/ARM tables are injected at startup. */
static void register_node_mote(int idx, const sim_mote_ops_t *ops) {
    mote_store[idx].id = nodes[idx].id;
    mote_store[idx].ops = ops;
    mote_store[idx].impl = &nodes[idx];
    sim_runtime_register_mote(&sim_rt, idx, &mote_store[idx]);
}

/* --- Type-dispatched accessors (now vtable dispatches) --- */

static int64_t node_sim_time_ns(int idx) {
    const sim_mote_t *m = &mote_store[idx];
    return m->ops->sim_time_ns(m);
}

static int64_t node_cycles(int idx) {
    const sim_mote_t *m = &mote_store[idx];
    return m->ops->cycles(m);
}

static uint32_t node_freq(int idx) {
    const sim_mote_t *m = &mote_store[idx];
    return m->ops->freq_hz(m);
}

static int64_t node_instructions(int idx) {
    const sim_mote_t *m = &mote_store[idx];
    return m->ops->instructions(m);
}

static const char *node_type_str(int idx) {
    return mote_store[idx].ops->kind;
}

/* When a console byte was written: the mote's console_time_ns op, else its
 * sim_time_ns.  An ARM node's sim_time_ns is pinned to its slice and moved
 * on at different points by the interpreter and the JIT, so its op returns
 * the simulated time of the writing cycle instead (arm_elf_mote.c). */
static int64_t node_console_time_ns(int idx) {
    const sim_mote_t *m = &mote_store[idx];
    return m->ops->console_time_ns ? m->ops->console_time_ns(m) : m->ops->sim_time_ns(m);
}

/* Shared mote-index → Cooja node-id resolver, handed to the services that
 * need it (timeline M32, progress M34, gdb M37) so they don't touch
 * nodes[]. */
static int mote_node_id(int mote_index) {
    if (mote_index < 0 || mote_index >= MAX_NODES) return -1;
    return nodes[mote_index].id;
}

/* M34: per-tick progress report is a service; this resolver hands it each
 * node's display fields so it needs no access to nodes[] / mote ops. */
static progress_service_t progress_svc;
static void progress_describe_node(int i, int *node_id, const char **type,
                                   int64_t *cycles, uint32_t *freq_hz) {
    *node_id = nodes[i].id;
    *type    = node_type_str(i);
    *cycles  = node_cycles(i);
    *freq_hz = node_freq(i);
}

/* M39: per-node scalars for the UI broadcast (the service supplies x/y/
 * last_tx/console itself from its stored pointers). */
static void ui_describe_node(int i, int *node_id, const char **type,
                             int64_t *cycles, uint32_t *freq_hz,
                             int64_t *sim_time) {
    *node_id  = nodes[i].id;
    *type     = node_type_str(i);
    *cycles   = node_cycles(i);
    *freq_hz  = node_freq(i);
    *sim_time = node_sim_time_ns(i);
}

/* --- RF TX/RX bridging --- */

/* Forward declarations */

/* Check available RXFIFO space for an emulated node. Firefly nodes have
 * two radios; we report the more constrained side so back-pressure
 * still pumps frames in/out correctly. */
/* --- Mote radio endpoint ops (M9.3) --------------------------------
 * Per-platform implementations registered on the radio bus at node
 * init.  All RF byte delivery, FIFO back-pressure, and mid-frame
 * checks dispatch through these — the bus no longer switches on node
 * type. */

/* All four kinds' radio endpoint ops live in their src/motes modules
 * (M19–M22); init_node registers them through the kind-registry row
 * (M23). */

/* Deliver one on-air byte to node idx's radio(s) via its registered ops. */
static inline void radio_receive_byte(int idx, uint8_t byte, int8_t rssi) {
    if (radio_bus.ops[idx])
        radio_bus.ops[idx]->receive_byte(radio_bus.mote[idx], byte, rssi);
}

/* frame_fifo_bytes lives in sim_radio_bus.c (M9.1) */

/* Emulated RX queue push/deliver/drain bodies moved to
 * src/sim/sim_radio_bus.c (M26).  emu_rx_queue[] / emu_rx_end_ns[] / the
 * RX stat counters now live on the bus. */

/* A test script's write(mote, s): the line s, ended as Cooja ends it.
 * Cooja's MspSerial.writeString sends s and then a newline (byte 10), so an
 * emulated mote (MSP430, ARM: any mote with sync_to_time) gets s + "\n".
 * A native mote gets s alone: ContikiRS232.writeString appends no newline,
 * the native firmware's own rs232.c ends the line (serial_line_input_byte(
 * 0x0a)).  Without it a Contiki-NG shell on an emulated mote never ran a
 * script's command (Contiki-NG's 09-ipv6 ping tests on CC2538 motes). */
static int js_write_line(int idx, const char *s, uint8_t *out) {
    int len = (int)strlen(s);
    memcpy(out, s, (size_t)len);
    if (idx >= 0 && idx < num_nodes && mote_store[idx].ops &&
        mote_store[idx].ops->sync_to_time)
        out[len++] = '\n';
    return len;
}

/* Process a SIM_EV_RX_BYTE event for an emulated receiver (M13: one
 * type-blind path for MSP430 and ARM).  Mirrors Cooja's
 * MspMoteTimeEvent: execute(t, 0) to advance the receiver's clock, then
 * receivedByte(), then requestImmediateWakeup. */
static void deliver_rx_byte(const sim_event_t *ev) {
    int idx = ev->node_idx;
    if (idx < 0 || idx >= num_nodes || !node_active(idx))
        return;
    sim_mote_t *m = &mote_store[idx];
    if (!m->ops->sync_to_time)
        return;  /* RX_BYTE events only target emulated motes */

    /* CC2420-carrying motes only: byte-flow stats + TSCH-ACK trace
     * (M16: the chip peek goes through get_interface — NULL means this
     * mote has no CC2420 and the debug block is skipped). */
    cc2420_t *cc = mote_cc2420(idx);
    if (cc) {
        stat_msp_byte_pop[idx]++;
        if (ev->sender_idx >= 0 && ev->sender_idx < num_nodes &&
            nodes[ev->sender_idx].id == 2 && nodes[idx].id == 1) {
            stat_msp_byte_pop_2_to_1++;
        }
    }

    /* The returned lead is not needed: see the wakeup below. */
    (void)m->ops->sync_to_time(m, ev->time_ns);

    const char *old_state_name = NULL;
    if (cc) {
        old_state_name = cc2420_state_name(cc);
        if (trace_tsch_ack_enabled() &&
            nodes[idx].id > 0 && nodes[idx].id <= 2) {
            trace_tsch_ack_log("byte event node=%d byte=%02x t=%.6f state_before=%s",
                               nodes[idx].id,
                               ev->byte, (double)ev->time_ns / 1e9,
                               old_state_name);
        }
    }

    radio_receive_byte(idx, ev->byte, ev->rssi);

    if (cc) {
        const char *new_state_name = cc2420_state_name(cc);
        if (trace_tsch_ack_enabled() &&
            nodes[idx].id > 0 && nodes[idx].id <= 2 &&
            strcmp(new_state_name, old_state_name) != 0) {
            trace_tsch_ack_log("byte event node=%d state %s -> %s",
                               nodes[idx].id,
                               old_state_name,
                               new_state_name);
        }
    }

    /* Match Cooja's MspMoteTimeEvent + requestImmediateWakeup:
     * execute(t, 0) first, then receivedByte(), then a same-time mote
     * wakeup request.  This used to request execute's next wakeup
     * (t + returned lead) first.  The lead is never negative, so that
     * request was never earlier than t, and with the if-earlier semantics
     * the pair leaves the same queue entry as the same-time request alone:
     * min(existing, t).  Nothing is scheduled between them, so the earlier
     * one only spent a sequence number, and pop order is unchanged. */
    sim_schedule_mote_wakeup_if_earlier(&sim_rt, idx, ev->time_ns);
}

/* Process a SIM_EV_RADIO_TIMER event (M9.5): the radio bus's per-receiver
 * RX-stall deadline.  The bus decides stale-vs-expired (fresher bytes
 * extend the deadline and re-arm); on true expiry, sync the mote's CPU
 * to the deadline time and fire ops->rx_stall so the chip can abandon a
 * mid-frame parse the way real HW's signal-loss detector would. */
static void deliver_radio_timer(const sim_event_t *ev) {
    int idx = ev->node_idx;
    if (idx < 0 || idx >= num_nodes || !node_active(idx))
        return;
    if (!radio_bus.ops[idx] || !radio_bus.ops[idx]->rx_stall)
        return;
    if (!sim_radio_bus_rx_stall_expired(&radio_bus, &sim_rt, idx, ev->time_ns))
        return;  /* deadline extended; bus re-armed */
    sim_mote_t *m = &mote_store[idx];
    if (m->ops->sync_to_time)
        m->ops->sync_to_time(m, ev->time_ns);
    radio_bus.ops[idx]->rx_stall(radio_bus.mote[idx]);
    sim_schedule_mote_wakeup_if_earlier(&sim_rt, idx, ev->time_ns);
}

/* byte_period_ns lives in sim_radio_bus.h (M9.1) */

/* (M13 sync_to_time + M25 rx_byte_sync/rx_pre_sync adapters moved to
 * src/motes/{msp430,arm}_elf_mote.c — M38.) */

/* Per-chip TX listener contexts live in node->rf_ctx[2] (M18 — the
 * rf_listener_ctx_t definition and rationale are in mote_impl.h).
 * nodes[] is static storage, so the captured addresses stay stable
 * across the chip's lifetime exactly as the old rf_ctx_slot0/1[]
 * arrays did. */

/* Forward decl — full body lives below. */
static void mixed_rf_tx_handler_radio(int sender_idx, int sender_radio, uint8_t byte);

/* Chip-side TX listener trampoline.  user_data is the per-(node, slot)
 * rf_listener_ctx_t the chip was registered with. */
static void mixed_rf_tx_chip_cb(void *user_data, uint8_t byte) {
    rf_listener_ctx_t *ctx = (rf_listener_ctx_t *)user_data;
    mixed_rf_tx_handler_radio(ctx->node_idx, ctx->radio_idx, byte);
}

/*
 * Native (Cooja-mote) channel sync. Emulated nodes push their channel
 * into the medium synchronously through chip-driver callbacks; native
 * motes have no such callback, so we read simRadioChannel and push it
 * into the medium at the moment it matters: just before each byte- or
 * frame-delivery decision involving a native node. This catches TSCH-
 * style mid-tick channel hops at the byte boundary where the medium
 * actually consults the value.
 *
 * Cheap inline guard — only does work when the channel actually changed.
 * Safe to call from the byte-delivery hot path.
 */
static inline void sync_native_node_channel(int idx) {
    if (idx < 0 || idx >= num_nodes) return;
    if (nodes[idx].type != NODE_NATIVE) return;
    int *p = nodes[idx].plat.native.simRadioChannel;
    if (!p) return;
    int ch = *p;
    if (radio_medium.nodes[idx].radios[0].channel == ch) return;
    radio_medium_set_channel(&radio_medium, idx, ch);
}

/*
 * Per-radio channel-change adapter — installed as the sim_host_t
 * radio_set_channel callback for off-SoC chip drivers (CC2420 on
 * MSP430 platforms, CC1200 on Firefly), and as the
 * cc2538_rfcore_set_channel_callback observer for the on-SoC RF Core.
 *
 * The chip driver passes its (radio_idx, channel) to the harness; we
 * convert to a global (node_idx, radio_idx) and push into the medium.
 * Sub-GHz channels are remapped onto the legacy sub-GHz channel base so
 * the CCA-busy heuristic above (which still keys on the legacy alias)
 * keeps working until we migrate it.
 */
static void mixed_node_radio_set_channel(mixed_node_t *node, int radio_idx,
                                          int channel) {
    int idx = (int)(node - nodes);
    if (idx < 0 || idx >= num_nodes) return;
    /* Trace stays runner-side (the spectrum-register + alias-mirror body
     * moved to sim_radio_bus_push_channel, M28). */
    int prev = radio_medium.nodes[idx].radios[radio_idx].channel;
    if (prev != channel)
        RTRACE("ch_set node=%d radio=%d ch=%d (was %d)",
               idx, radio_idx, channel, prev);
    sim_radio_bus_push_channel(&radio_bus, &sim_rt, idx, radio_idx, channel);
}

/* sim_host_t adapter (off-SoC chip drivers). */
static void mixed_host_radio_set_channel(void *user_data, int radio_idx,
                                          int channel) {
    mixed_node_radio_set_channel((mixed_node_t *)user_data, radio_idx, channel);
}

/* Phase 12: TX-power push → the medium scales range by indicator/max.  Range
 * now depends on power, so recompute neighbors (firmware sets power once at
 * init; a recompute keeps the directional lists current). */
static void mixed_host_radio_set_power(void *user_data, int radio_idx,
                                       int indicator, int max) {
    mixed_node_t *node = (mixed_node_t *)user_data;
    int idx = (int)(node - nodes);
    if (idx < 0 || idx >= num_nodes) return;
    radio_medium_set_radio_power(&radio_medium, idx, radio_idx, indicator, max);
    radio_medium_compute_neighbors(&radio_medium);
    /* The TX power indicator for the energy estimate (CC2420 PA_LEVEL),
     * stamped where the TXCTRL write executes: the node's state clock (a
     * kind with none: its last state stamp). */
    if (sim_runtime_power_states(&sim_rt) && radio_idx == 0 && !power_booting) {
        int64_t t = node->type == NODE_MSP430 ? msp430_elf_mote_state_ns(node)
                  : node->type == NODE_ARM    ? arm_elf_mote_state_ns(node)
                  : node->state_stamp_ns;
        mixed_component_state_handler(node, SIM_COMP_TX_POWER, 0, indicator, "radio", t);
    }
}

/* cc2538_rfcore observer adapter (on-SoC, slot 0 = 2.4 GHz). */
static void mixed_rfcore_channel_callback(void *user_data, int channel) {
    mixed_node_radio_set_channel((mixed_node_t *)user_data, /*radio_idx=*/0, channel);
}

/* The energy on a node's channel, for every chip's CCA and RSSI and the
 * Renode device's busy bit: the bus answers it from the frames on the air
 * at the node's own current time. */
static int mixed_channel_energy(void *user_data, int radio_idx, int64_t at_ns,
                                int64_t span_ns) {
    mixed_node_t *node = (mixed_node_t *)user_data;
    return sim_radio_bus_node_energy(&radio_bus, &sim_rt, (int)(node - nodes),
                                     radio_idx, at_ns, span_ns);
}

/*
 * Byte-level TX handler: called by CC2420 and CC2538 RF when transmitting
 * individual bytes. Also called by native_check_radio_tx() when converting
 * a native frame to byte-stream for emulated receivers.
 *
 * Strategy: always buffer bytes for emulated receivers. When the per-sender
 * frame assembler signals frame complete, decide per-receiver:
 *   - RXFIFO has room -> deliver synchronously (auto-ACK works)
 *   - RXFIFO full -> queue for later delivery via mini-step
 *
 * Re-entrancy guard: auto-ACK bytes from synchronous delivery re-enter
 * this handler. Those bytes are buffered and flushed after the outer
 * delivery completes to prevent byte interleaving.
 *
 * M9.4: the per-byte path (byte clock, capture, frame assembly,
 * medium-filtered dispatch, re-entrancy depth) lives in
 * sim_radio_bus_tx_byte(); the runner provides the host hooks below —
 * node lifecycle, native channel pulls, debug stats, and the
 * frame-complete delivery machinery (which mini-steps receivers and so
 * must stay outside the bus per refactor-plan §3.9). */

/* Legacy entry: callers that don't carry a sender_radio (native motes,
 * JS motes, frame-to-byte conversion in mixed_js_rf_handler) treat the
 * sender as slot 0. */
static void mixed_rf_tx_handler(void *user_data, uint8_t byte) {
    mixed_node_t *sender = (mixed_node_t *)user_data;
    int sender_idx = (int)(sender - nodes);
    mixed_rf_tx_handler_radio(sender_idx, 0, byte);
}

static void mixed_rf_tx_handler_radio(int sender_idx, int sender_radio, uint8_t byte) {
    if (sender_idx < 0 || sender_idx >= num_nodes) return;
    rf_byte_count++;
    channels_dirty = true;
    if (csim_radio_trace_enabled()) {
        int s_ch = (sender_idx >= 0 && sender_radio >= 0)
            ? radio_medium.nodes[sender_idx].radios[sender_radio].channel : -1;
        RTRACE("tx_byte node=%d radio=%d ch=%d byte=0x%02x state=%d zc=%d",
               sender_idx, sender_radio, s_ch, byte,
               tx_asm[sender_idx].state, tx_asm[sender_idx].zero_count);
    }
    /* Native sender: pull channel into the medium right now. Chip-emulated
     * senders push synchronously through their FSCTRL/FREQ callbacks, so
     * this only matters for native (Cooja) motes. */
    sync_native_node_channel(sender_idx);
    sim_radio_bus_tx_byte(&radio_bus, &sim_rt, sender_idx, sender_radio, byte);
}

/* --- Radio-bus host hooks (M9.4) ----------------------------------- */

static bool bus_host_node_active(void *user, int idx) {
    (void)user;
    return node_active(idx) != 0;
}

/* M26: the bus delivered a frame's on-air bytes to emulated receiver
 * idx over [start_ns, end_ns]; emit the RX timeline + radio state (the
 * observability that used to live inline in emu_deliver_bytes). */
static void bus_host_on_rx(void *user, int idx, int64_t start_ns,
                           int64_t end_ns) {
    (void)user;
    if (!ui_service_observing(&ui_svc)) return;
    emit_radio_obs(idx, start_ns, SIM_OBS_RADIO_RX_START);
    emit_radio_obs(idx, end_ns, SIM_OBS_RADIO_RX_END);
    node_states[idx].radio_state = SIM_RADIO_ON;
}

static void bus_host_on_tx_byte(void *user, int sender, uint8_t byte,
                                int64_t byte_time_ns, int depth) {
    (void)user;
    node_last_tx_ns[sender] = byte_time_ns;
    cc2420_t *scc = mote_cc2420(sender);
    if (depth > 0 && trace_tsch_ack_enabled() && scc) {
        trace_tsch_ack_log("reentrant tx byte sender=%d state=%s byte=%02x depth=%d",
                           nodes[sender].id,
                           cc2420_state_name(scc),
                           byte, depth);
    }
}

static void bus_host_on_byte_accepted(void *user, int sender, int receiver,
                                      uint8_t byte, int depth) {
    (void)user;
    /* CC2420-carrying receivers only (M16: chip presence, not type). */
    cc2420_t *rcc = mote_cc2420(receiver);
    if (!rcc) return;
    if (depth > 0 && trace_tsch_ack_enabled() &&
        mote_cc2420(sender) != NULL &&
        nodes[sender].id == 1 && nodes[receiver].id == 2) {
        trace_tsch_ack_log("ack-byte queued 1->2 byte=%02x rx_state=%s node2_sim=%.6f",
                           byte,
                           cc2420_state_name(rcc),
                           (double)node_sim_time_ns(receiver) / 1e9);
    }
    stat_msp_byte_push[receiver]++;
    if (nodes[sender].id == 2 && nodes[receiver].id == 1)
        stat_msp_byte_push_2_to_1++;
}

/* Frame-complete observability hooks (M27): the delivery policy moved
 * to sim_radio_bus_frame_complete; these emit the TX/RX timeline, PCAP,
 * packet-analyzer prints, and traces from the bus's notifications. */
static void bus_host_frame_observed(void *user,
                                    const sim_radio_frame_info_t *fi) {
    (void)user;
    int sender_idx = fi->sender_idx;
    int sender_radio = fi->sender_radio;
    int64_t accurate_tx_start = fi->tx_start_ns;
    int64_t accurate_tx_end = fi->tx_end_ns;

    if (csim_radio_trace_enabled()) {
        int s_ch = radio_medium.nodes[sender_idx].radios[sender_radio].channel;
        RTRACE("tx_frame_complete node=%d radio=%d ch=%d "
               "subghz=%d expected_len=%d payload_count=%d",
               sender_idx, sender_radio, s_ch,
               fi->subghz ? 1 : 0, fi->expected_len,
               tx_asm[sender_idx].payload_count);
    }

    stat_rf_frames++;

    cc2420_t *trace_scc = mote_cc2420(sender_idx);
    if (trace_tsch_ack_enabled() && trace_scc &&
        (fi->expected_len == 23 || fi->expected_len == 19 ||
         fi->expected_len == 17)) {
        trace_tsch_ack_log("frame-complete sender=%d len=%d start=%.6f end=%.6f state=%s",
                           nodes[sender_idx].id, fi->expected_len,
                           (double)accurate_tx_start / 1e9,
                           (double)accurate_tx_end / 1e9,
                           cc2420_state_name(trace_scc));
    }

    if (sim_runtime_power_states(&sim_rt))
        emit_airtime_obs(sender_idx, accurate_tx_start, accurate_tx_end,
                         fi->expected_len, fi->total_air_bytes,
                         fi->sender_byte_ns, false);

    if (ui_service_observing(&ui_svc)) {
        emit_radio_obs(sender_idx, accurate_tx_start, SIM_OBS_RADIO_TX_START);
        emit_radio_obs(sender_idx, accurate_tx_end,   SIM_OBS_RADIO_TX_END);
        node_states[sender_idx].radio_state = SIM_RADIO_ON;
    }

    if (ui_service_observing(&ui_svc) || verbose || pcap_service_is_open(&pcap_svc) ||
        sim_runtime_frame_events(&sim_rt) || json_export_is_open(&json_export_svc)) {
        /* The capture is never longer than the air bytes it is cut from
         * (a sub-GHz MAC frame of at most RADIO_BUS_SUBGHZ_MAX_LEN plus 3). */
        uint8_t cap[sizeof ((tx_frame_capture_t *)0)->bytes];
        int cap_len = sim_radio_frame_capture(fi->capture, fi->capture_len,
                                              fi->subghz, fi->subghz_phr_len,
                                              cap, (int)sizeof cap);
        if (cap_len > 0) {
            pcap_service_write(&pcap_svc, accurate_tx_start,
                               cap + 1, cap_len - 1);
            /* The frame on record for events.ndjson: the MAC frame with its
             * FCS, as the pcap gets it, with the bus's start and end. */
            if (json_export_is_open(&json_export_svc))
                emit_tx_obs(sender_idx, accurate_tx_start, accurate_tx_end,
                            radio_medium.nodes[sender_idx].radios[sender_radio].channel,
                            cap + 1, cap_len - 1);
            pkt_info_t pinfo;
            pkt_analyze(cap, cap_len, &pinfo);
            if (verbose)
                fprintf(stderr, "  [PKT] Node %d TX: %s\n",
                        nodes[sender_idx].id, pinfo.summary);
            if (verbose && cap_len < 120 &&
                (pinfo.dst_mode == 3 || cap_len > 80)) {
                fprintf(stderr, "  [HEX] ");
                for (int h = 0; h < cap_len; h++)
                    fprintf(stderr, "%02x", cap[h]);
                fprintf(stderr, "\n");
            }
            /* M57: the verbose [UIP] dump (sender MSP430 chip-memory read)
             * moved into the MSP430 module; the call is type-blind (no-op
             * unless MSP430 node 1). */
            if (verbose)
                msp430_elf_mote_dump_uip(&nodes[sender_idx]);
            if (ui_service_observing(&ui_svc) || sim_runtime_frame_events(&sim_rt))
                emit_frame_obs(sender_idx, accurate_tx_start, true,
                               pinfo.summary, cap + 1, cap_len - 1);
        }
    }

    /* [RF] receiver-list trace (verbose): which receivers would pass the
     * spectrum/channel gate.  Non-probabilistic check; matches the bus's
     * snapshot eligibility. */
    if (verbose) {
        fprintf(stderr, "  [RF] Node %d TX frame (%d bytes) @ %.3f s -> receivers:",
                nodes[sender_idx].id, fi->expected_len,
                (double)sim_runtime_now_ns(&sim_rt) / 1e9);
        for (int i = 0; i < num_nodes; i++) {
            if (i == sender_idx ||
                radio_bus.delivery[i] == SIM_RADIO_DELIVERY_SYNC ||
                !node_active(i))
                continue;
            int rr = sim_radio_bus_pick_receiver_radio(&radio_medium,
                                                       sender_idx,
                                                       sender_radio, i);
            if (rr < 0) continue;
            if (radio_medium_filter_frame_radio(&radio_medium, sender_idx,
                                                 sender_radio, i, rr))
                fprintf(stderr, " %d", nodes[i].id);
        }
        fprintf(stderr, "\n");
    }
}

/* Per emulated receiver: the bus's delivery outcome for this frame. */
static void bus_host_on_rx_frame(void *user, const sim_radio_frame_info_t *fi,
                                 int receiver, int outcome,
                                 const uint8_t *data, int len,
                                 int64_t coll_start_ns, int64_t prev_rx_end_ns) {
    (void)user;
    int sender_idx = fi->sender_idx;
    int i = receiver;
    switch (outcome) {
    case SIM_RADIO_RX_STALE_BUFFER:
        if (verbose)
            fprintf(stderr,
                    "  [RF-BUF] dropping stale/misaligned buffer for node %d: "
                    "count=%d expected=%d sender=%d\n",
                    nodes[i].id, len, fi->total_air_bytes, nodes[sender_idx].id);
        break;
    case SIM_RADIO_RX_COLLIDED:
        if (verbose)
            fprintf(stderr, "  [COLLISION] Node %d->%d frame dropped @ %.3f s "
                    "(channel busy until %.3f s)\n",
                    nodes[sender_idx].id, nodes[i].id,
                    (double)coll_start_ns / 1e9,
                    (double)prev_rx_end_ns / 1e9);
        if (ui_service_observing(&ui_svc)) {
            int64_t intf_dur = (int64_t)len * fi->sender_byte_ns;
            emit_radio_obs(i, fi->tx_start_ns, SIM_OBS_RADIO_INTERFERENCE);
            emit_radio_obs(i, fi->tx_start_ns + intf_dur, SIM_OBS_RADIO_RX_END);
        } else if (json_export_is_open(&json_export_svc)) {
            emit_radio_obs(i, fi->tx_start_ns, SIM_OBS_RADIO_INTERFERENCE);
        }
        break;
    case SIM_RADIO_RX_DIRECT: {
        cc2420_t *trace_rcc = mote_cc2420(i);
        if (trace_tsch_ack_enabled() &&
            mote_cc2420(sender_idx) != NULL && nodes[sender_idx].id == 2 &&
            trace_rcc != NULL && nodes[i].id == 1 && fi->expected_len == 23) {
            int64_t delivery_start = fi->subghz ? sim_runtime_now_ns(&sim_rt)
                                                : fi->tx_start_ns;
            trace_tsch_ack_log("deliver data 2->1 start=%.6f node1_state=%s",
                               (double)delivery_start / 1e9,
                               cc2420_state_name(trace_rcc));
        }
        if ((ui_service_observing(&ui_svc) || sim_runtime_frame_events(&sim_rt)) && len > 5) {
            uint8_t cap[RF_BUF_SIZE + 8];
            int cap_len = sim_radio_frame_capture(data, len, fi->subghz,
                                                  fi->subghz_phr_len,
                                                  cap, (int)sizeof cap);
            if (cap_len > 0) {
                pkt_info_t rxinfo;
                pkt_analyze(cap, cap_len, &rxinfo);
                emit_frame_obs(i, fi->tx_start_ns, false, rxinfo.summary,
                               cap + 1, cap_len - 1);
            }
        }
        break;
    }
    case SIM_RADIO_RX_QUEUED:
    default:
        break;
    }
}

/* A data delivery to `data_receiver` triggered an auto-ACK. */
static void bus_host_on_ack(void *user, const sim_radio_frame_info_t *fi,
                            int data_receiver, int64_t ack_start_ns,
                            int ack_byte_count) {
    (void)user;
    int64_t ack_dur = (int64_t)ack_byte_count * fi->sender_byte_ns;
    if (sim_runtime_power_states(&sim_rt))
        emit_airtime_obs(data_receiver, ack_start_ns, ack_start_ns + ack_dur,
                         ack_byte_count > 6 ? ack_byte_count - 6 : 0,
                         ack_byte_count, fi->sender_byte_ns, true);
    if (!ui_service_observing(&ui_svc)) return;
    emit_radio_obs(data_receiver, ack_start_ns, SIM_OBS_RADIO_TX_START);
    emit_radio_obs(data_receiver, ack_start_ns + ack_dur, SIM_OBS_RADIO_TX_END);
}

/*
 * Frame-level TX handler: called by native_check_radio_tx() when a native
 * node transmits. Delivers the frame directly to other native nodes and
 * converts to byte-stream for emulated nodes.
 */
static void mixed_rf_frame_handler(void *user_data, const uint8_t *frame, int len) {
    mixed_node_t *sender = (mixed_node_t *)user_data;
    int sender_idx = (int)(sender - nodes);

    /* TX-side bookkeeping stays runner-side; the delivery loop +
     * interference marking moved to sim_radio_bus_tx_frame (M28). */
    stat_rf_frames++;
    channels_dirty = true;  /* TX happened, channels may have changed */
    node_last_tx_ns[sender_idx] = sim_runtime_now_ns(&sim_rt);
    sim_radio_bus_tx_frame(&radio_bus, &sim_rt, sender_idx, frame, len);
}

/* (mixed_deliver_rf_bytes and its emu_deliver_bytes forwarder are gone:
 * they delivered rf_pending[] bytes to a native, but natives are SYNC
 * receivers, fed by the bus as each byte is sent, and rf_pending[] is only
 * staged for BATCH receivers — so there was never anything to deliver.) */

/* Drain queued RX frames for an emulated node — body moved to
 * sim_radio_bus_drain_rx (M26); thin forwarder keeps call sites
 * unchanged. */
static void emu_rx_queue_drain(int idx) {
    sim_radio_bus_drain_rx(&radio_bus, &sim_rt, idx);
}

/* --- UART callback --- */

static void mixed_uart_callback(void *user_data, uint8_t byte) {
    mixed_node_t *node = (mixed_node_t *)user_data;
    uart_byte_count++;

    /* Kernel observer stream: every console byte, every node.  The
     * serial bridge service filters on its bridged mote; other
     * subscribers (timeline) ignore the kind.  See refactor plan §3.11
     * for why raw bytes and assembled lines are separate kinds. */
    {
        int nidx = (int)(node - nodes);
        sim_observer_event_t ev = { .kind = SIM_OBS_MOTE_UART_BYTE,
                                    .time_ns = node_console_time_ns(nidx),
                                    .mote_index = nidx, .radio_idx = -1 };
        ev.u.uart.byte = byte;
        sim_runtime_emit(&sim_rt, &ev);
    }

    if (byte == '\n') {
        node->line_buf[node->line_pos] = '\0';
        int nidx = (int)(node - nodes);
        int64_t ns = node_console_time_ns(nidx);
        /* The shell service prints this same line per its console mask
         * when it is active (it also feeds log files). */
        if (verbose && !shell_service_active(&shell_svc))
            printf("  %7.3f [Node %d/%s] %s\n", (double)ns / 1e9,
                   node->id, node_type_str(nidx), node->line_buf);
        /* test engines receive this line via test_engine_observer */
        if (ui_service_observing(&ui_svc))
            ui_service_add_console_line(&ui_svc, nidx, ns, node->line_buf);
        /* Kernel observer stream: assembled console line.  The
         * external-command service tees this into COOJA.testlog. */
        {
            sim_observer_event_t lev = { .kind = SIM_OBS_MOTE_LOG_LINE,
                                         .time_ns = ns,
                                         .mote_index = nidx, .radio_idx = -1 };
            lev.u.log_line.line = node->line_buf;
            lev.u.log_line.len = node->line_pos;
            lev.u.log_line.node_id = node->id;
            sim_runtime_emit(&sim_rt, &lev);
        }
        node->line_pos = 0;
    } else if (byte == '\r') {
        /* ignore */
    } else if (node->line_pos < (int)sizeof(node->line_buf) - 1) {
        node->line_buf[node->line_pos++] = (char)byte;
    }
}

/* --- Serial bridge inject callback ---
 *
 * Socket + ring plumbing lives in sim_serial_bridge (milestone 8.1);
 * this callback is the mote-type-specific injection half the bridge
 * drains its RX ring through.  It stays in the runner because native
 * injection touches the shared-memory serial buffer, MSP430 injection
 * steps the CPU at baud-rate intervals, and ARM injection feeds the
 * CC2538 UART directly — all of which need node internals until the
 * Phase 2 mote vtable provides a serial-input op. */

/* ============================================================
 * M14: serial_input mote-op adapters + the single injection helper.
 *
 * One delivery contract per platform (bodies verbatim from the former
 * ss_inject_into_node type switch, generalized from ss_node_idx to the
 * mote's own slot).  All five former injection sites — the serial
 * bridge callback and the four TEST_ACTION_SEND/SEND_ALL blocks —
 * funnel through inject_serial().
 * ============================================================ */

/* (Native serial_input — Cooja rs232 append + immediate wakeup — lives
 * in native_cooja_mote.c, M20.) */

/* (MSP430 baud-paced serial_input + ARM cc2538 serial_input moved to
 * src/motes/{msp430,arm}_elf_mote.c — M38.  JS has no console input
 * (js_app_mote.c, M19); native append lives in native_cooja_mote.c.) */

/* The single serial-injection entry point: dispatch to the mote's
 * platform delivery contract.  Returns bytes consumed. */
static int inject_serial(int idx, const uint8_t *buf, int len) {
    if (idx < 0 || idx >= num_nodes || len <= 0) return 0;
    sim_mote_t *m = &mote_store[idx];
    return m->ops->serial_input(m, buf, len);
}

/* Serial-bridge callback: inject into the bridged node. */
static int ss_inject_into_node(void *user, const uint8_t *buf, int len) {
    (void)user;
    return inject_serial(ss_node_idx, buf, len);
}

/* M31: adopt the serial-bridge and external-command services onto the
 * sim_service host.  init adopts the already-started struct (the runner
 * still constructs them at their config-gated call sites, preserving the
 * existing warn-and-continue error handling); the host owns the poll
 * cadence (sim_service_poll_all) and reverse-order teardown
 * (sim_service_destroy_all). */
static int ss_bridge_svc_init(sim_runtime_t *sim, const void *cfg, void **state) {
    (void)sim; *state = (void *)cfg; return 0;
}
static void ss_bridge_svc_poll(sim_runtime_t *sim, void *state) {
    (void)sim; sim_serial_bridge_poll((sim_serial_bridge_t *)state);
}
static void ss_bridge_svc_destroy(sim_runtime_t *sim, void *state) {
    (void)sim; sim_serial_bridge_stop((sim_serial_bridge_t *)state);
}
static const sim_service_ops_t ss_bridge_service_ops = {
    .name    = "serial-bridge",
    .init    = ss_bridge_svc_init,
    .destroy = ss_bridge_svc_destroy,
    .poll    = ss_bridge_svc_poll,
};

static int ss_extcmd_svc_init(sim_runtime_t *sim, const void *cfg, void **state) {
    (void)sim; *state = (void *)cfg; return 0;
}
static void ss_extcmd_svc_poll(sim_runtime_t *sim, void *state) {
    (void)sim; sim_external_command_poll((sim_external_command_t *)state);
}
static void ss_extcmd_svc_destroy(sim_runtime_t *sim, void *state) {
    (void)sim; sim_external_command_stop((sim_external_command_t *)state);
}
static const sim_service_ops_t ss_extcmd_service_ops = {
    .name    = "external-command",
    .init    = ss_extcmd_svc_init,
    .destroy = ss_extcmd_svc_destroy,
    .poll    = ss_extcmd_svc_poll,
};

static void ss_cleanup(void) {
    sim_service_destroy_all(&sim_rt);
}

/* (Extension → board → mote-kind resolution: sim_board_for_path()
 * row + sim_mote_kind_for() — the Phase 3 extension ladders and the
 * Phase 4 node_type_for_board switch are both gone, M23.) */

/* --- MSP430 node initialization --- */

/* (MSP430 boot policy — ELF load, ds2411/xmem/infomem/node-id/
 * Z1-linkaddr patches, run-to-main, run-to-ready — lives in
 * src/motes/msp430_elf_mote.c, M21.) */

/* --- ARM node initialization --- */

/* (ARM boot policy — ELF load, cc2538/firefly/nrf52840/nrf54l15 chip
 * wiring, FICR/RFRND seeding, node-id/linkaddr patches, run-to-main,
 * run-until-event + step-past-first-event — lives in
 * src/motes/arm_elf_mote.c, M22.) */

/* --- Native node initialization --- */

/* (Native boot policy lives in src/motes/native_cooja_mote.c — M20.) */

/* JS node TX handler: when mote.send(bytes) fires, bridge the frame to
 * both native receivers (frame-level) and emulated receivers (byte-stream
 * via mixed_rf_tx_handler with PHY wrapping). */
static void mixed_js_rf_handler(void *user_data, const uint8_t *frame, int len) {
    mixed_node_t *sender = (mixed_node_t *)user_data;

    /* Frame-level delivery to native receivers */
    mixed_rf_frame_handler(user_data, frame, len);

    /* Byte-stream delivery to emulated receivers: wrap with PHY
     * (4x0x00 preamble + 0x7A SFD + length) and feed mixed_rf_tx_handler. */
    uint8_t bytes[160];
    int n = native_frame_to_bytes(frame, len, bytes, (int)sizeof(bytes));
    for (int i = 0; i < n; i++)
        mixed_rf_tx_handler(sender, bytes[i]);
}

/* External motes: as above, but the frame goes on the air at the peer's own
 * stamp.  A peer that emulates a CPU lags the kernel, so an acknowledgement
 * it computed from the frame's true end is stamped inside the slice just
 * executed; putting it on the air at the end of that slice instead is what
 * made the Sky root's CSMA retransmit every unicast. */
static void mixed_ext_rf_handler(void *user_data, const uint8_t *frame, int len,
                                 int64_t at_ns) {
    mixed_node_t *sender = (mixed_node_t *)user_data;
    int sender_idx = (int)(sender - nodes);

    /* Per-exchange ACK timing: the peer's frame start against the accurate
     * on-air end of the last frame handed to it.  For an acknowledgement
     * this is the 802.15.4 turnaround, and the number the Sky's CSMA window
     * is judged against. */
    if (verbose && at_ns > 0) {
        int64_t frame_end = sim_radio_bus_consumer_frame_end_ns(&radio_bus,
                                                                sender_idx);
        if (frame_end > 0)
            printf("  [ACK-dt] node %d: frame end %.6f s, peer TX %.6f s, "
                   "delta %+.1f us (%d B)\n",
                   sender->id, (double)frame_end / 1e9, (double)at_ns / 1e9,
                   (double)(at_ns - frame_end) / 1000.0, len);
    }

    stat_rf_frames++;
    channels_dirty = true;
    node_last_tx_ns[sender_idx] = sim_runtime_now_ns(&sim_rt);
    sim_radio_bus_tx_frame_at(&radio_bus, &sim_rt, sender_idx, frame, len,
                              at_ns);

    /* Arm the byte clock at the stamp too, so the emulated receivers'
     * per-byte schedule runs from there and not from the slice end. */
    sim_radio_bus_set_tx_at(&radio_bus, sender_idx, at_ns);
    uint8_t bytes[160];
    int n = native_frame_to_bytes(frame, len, bytes, (int)sizeof(bytes));
    for (int i = 0; i < n; i++)
        mixed_rf_tx_handler(sender, bytes[i]);
}

/* (JS boot policy lives in src/motes/js_app_mote.c — M19.) */

/* --- Top-level node init (dispatches by type) --- */

/* TSCH channel sync for native motes (M20): the module's tick pushes
 * the mote's current channel into the runner-owned radio medium.
 * Dissolves into the bus in Phase 5. */
static void mixed_native_channel_sync(int slot, int channel) {
    radio_medium_set_channel(&radio_medium, slot, channel);
}

/* Runner glue bundle for the per-kind mote modules (Phase 4, M18 —
 * see mote_impl.h).  One static instance; init_node() stamps it on
 * every node.  All referenced callbacks are defined above.  The
 * MSP430/ARM boot bodies still call the callbacks directly until
 * M21/M22 move them into src/motes/. */
static const sim_mote_env_t mixed_mote_env = {
    .sim                   = &sim_rt,
    .radio_bus             = &radio_bus,
    .verbose               = &verbose,
    .node_start_ns         = node_start_ns,
    .uart_byte             = mixed_uart_callback,
    .chip_tx_byte          = mixed_rf_tx_chip_cb,
    .radio_set_channel     = mixed_host_radio_set_channel,
    .radio_set_power       = mixed_host_radio_set_power,
    .rfcore_state_change   = mixed_rf_state_handler,
    .radio_state_change    = mixed_radio_state_handler,
    .cpu_state_change      = mixed_cpu_state_handler,
    .component_state_change = mixed_component_state_handler,
    .rfcore_channel_change = mixed_rfcore_channel_callback,
    .channel_energy        = mixed_channel_energy,
    .rf_tx_byte            = mixed_rf_tx_handler,
    .rf_frame              = mixed_rf_frame_handler,
    .js_rf_frame           = mixed_js_rf_handler,
    .ext_rf_frame_at       = mixed_ext_rf_handler,
    .native_channel_sync   = mixed_native_channel_sync,
};

/* The loaded config, for per-node attributes init_node applies after boot
 * (peripherals).  `config` itself is a local of the runner entry point;
 * this pointer is set once it has been loaded and stays valid for the
 * run (reboots and timed "add" actions go through init_node too). */
static const sim_normalized_config_t *node_cfg_src = NULL;

/* The board a firmware image runs on: the "board:" of a config mote type
 * that names this image, else the image's extension.  NULL (with `err`
 * set) when neither says — there is no default board any more. */
/* --board NAME: the board of firmware images given on the command line,
 * which have no mote type to carry a "board:". */
static const char *g_cli_board = NULL;
/* --board FILE=NAME (repeatable): the board of that image alone, so a list
 * may mix images named <app>.<board> with one whose name does not say
 * (cngsim gives it for an image whose build directory names its board). */
#define MAX_CLI_IMAGE_BOARDS 64
static struct { char path[PATH_MAX]; const char *board; } g_cli_image_board[MAX_CLI_IMAGE_BOARDS];
static int g_cli_image_boards = 0;

/* Same file: the same name, or two names for one file (a relative and an
 * absolute path, a symlink). */
static bool same_file(const char *a, const char *b) {
    if (strcmp(a, b) == 0) return true;
    struct stat sa, sb;
    return stat(a, &sa) == 0 && stat(b, &sb) == 0 &&
           sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

/* The config mote type each slot is (index into node_cfg_src->mote_types),
 * or -1 for an image named only by its path.  The type, not the firmware
 * file, is the node's identity: two types may share an image and differ in
 * board, and reboot, Save and the UI keep to the one the node was given. */
static int node_type_of[MAX_NODES];

static int mote_type_index(const char *name) {
    if (!node_cfg_src || !name || !name[0]) return -1;
    for (int t = 0; t < node_cfg_src->mote_type_count && t < SIM_MAX_MOTE_TYPES; t++)
        if (strcmp(node_cfg_src->mote_types[t].name, name) == 0) return t;
    return -1;
}

static const sim_board_desc_t *board_for_firmware(const char *firmware_path, int type_idx,
                                                  char *err, size_t errlen) {
    const char *board = NULL;
    if (type_idx >= 0) {
        const char *b = node_cfg_src->mote_types[type_idx].board;
        return sim_board_resolve(firmware_path, b[0] ? b : NULL, err, errlen);
    }
    /* No type (a v1 node, an image added by path): the first type naming
     * the same image with a board, as a v1 config's types are only that. */
    if (node_cfg_src) {
        for (int t = 0; t < node_cfg_src->mote_type_count && t < SIM_MAX_MOTE_TYPES; t++) {
            const sim_mote_type_t *mt = &node_cfg_src->mote_types[t];
            if (mt->board[0] && mt->firmware[0] &&
                same_file(mt->firmware, firmware_path)) {
                board = mt->board;
                break;
            }
        }
    }
    for (int k = 0; !board && k < g_cli_image_boards; k++)
        if (same_file(g_cli_image_board[k].path, firmware_path))
            board = g_cli_image_board[k].board;
    if (!board) board = g_cli_board;
    return sim_board_resolve(firmware_path, board, err, errlen);
}

/* 0 on success; INIT_NODE_NO_BOARD if the image names no board, before
 * anything about the slot changed; another negative value if boot failed
 * after the slot was registered. */
#define INIT_NODE_NO_BOARD (-2)
/* The UI's node card: the config's name and meta for the node (configured
 * nodes only), its board and its firmware file. */
static void ui_label_node(int i, const char **name, const char **board,
                          const char **firmware, const char **meta) {
    if (node_cfg_src && i < node_cfg_src->node_count) {
        *name = node_cfg_src->nodes[i].name;
        *meta = node_cfg_src->nodes[i].meta;
    }
    if (nodes[i].board) *board = nodes[i].board->label;
    const char *slash = strrchr(nodes[i].firmware_path, '/');
    *firmware = slash ? slash + 1 : nodes[i].firmware_path;
}

/* Idle-loop skipping for ARM nodes (docs/idle-skip.md): the config's
 * idle_skip, overridden by --idle-skip / --no-idle-skip.  Read by
 * init_node, so reboots and added nodes get it too. */
static bool g_idle_skip;

static int init_node(int idx, const char *firmware_path,
                     const char *secure_firmware_path, int node_id, int type_idx) {
    char board_err[512];
    const sim_board_desc_t *board =
        board_for_firmware(firmware_path, type_idx, board_err, sizeof(board_err));
    if (!board) {
        fprintf(stderr, "%s\n", board_err);
        return INIT_NODE_NO_BOARD;
    }
    mixed_node_t *node = &nodes[idx];
    memset(node, 0, sizeof(*node));
    node_type_of[idx] = type_idx;
    /* Clock deviation from config (Cooja MspClock deviation).  Set here, not
     * by the caller: reboots and added nodes come through init_node too, and
     * a deviation left at 0 freezes the mote's clock. */
    node->clock_deviation = (node_cfg_src && idx < node_cfg_src->node_count &&
                             node_cfg_src->nodes[idx].clock_deviation > 0.0)
                            ? node_cfg_src->nodes[idx].clock_deviation : 1.0;
    /* Phase 3: one registry lookup owns the board decision — node kind,
     * arch platform name, and banner label all come from the row.
     * M23: the kind row owns boot + radio registration + ops. */
    node->board = board;
    node->idle_skip = g_idle_skip;
    const sim_mote_kind_t *kind =
        sim_registry_mote_kind_for(&g_registry, node->board->kind);
    node->type = kind->node_type;
    if (node->type == NODE_NATIVE)
        have_native = true;
    node->id = node_id;
    if (json_export_is_open(&json_export_svc)) {
        sim_observer_event_t ev = { .kind = SIM_OBS_MOTE_ADDED,
                                    .time_ns = sim_runtime_now_ns(&sim_rt),
                                    .mote_index = idx, .radio_idx = -1 };
        ev.u.mote.node_id = node_id;
        sim_runtime_emit(&sim_rt, &ev);
    }
    node->slot = idx;
    node->env = &mixed_mote_env;
    snprintf(node->firmware_path, sizeof(node->firmware_path), "%s", firmware_path);
    if (secure_firmware_path && secure_firmware_path[0])
        snprintf(node->secure_firmware_path, sizeof(node->secure_firmware_path),
                 "%s", secure_firmware_path);
    /* M11: bind + register the kernel-facing mote object early so the
     * node_* vtable accessors work during platform init below. */
    register_node_mote(idx, kind->ops);
    memset(&rf_pending[idx], 0, sizeof(rf_pending[idx]));
    memset(&emu_rx_queue[idx], 0, sizeof(emu_rx_queue[idx]));
    memset(&tx_cap[idx], 0, sizeof(tx_cap[idx]));
    sim_cancel_mote_events(&sim_rt, idx);
    sim_runtime_bump_mote_generation(&sim_rt, idx);
    sim_radio_bus_reset_node(&radio_bus, idx);
    emu_rx_end_ns[idx] = 0;
    sim_radio_bus_asm_reset(&tx_asm[idx]);

    if (node->secure_firmware_path[0])
        printf("Initializing node %d (%s + secure %s) as %s...\n", node_id,
               firmware_path, node->secure_firmware_path, node->board->label);
    else
        printf("Initializing node %d (%s) as %s...\n", node_id, firmware_path,
               node->board->label);

    power_booting = true;
    int rc = kind->boot(node, idx, firmware_path, node_id, &mixed_mote_env);
    power_booting = false;
    if (rc != 0)
        return rc;

    /* Per-node "peripherals" (off-SoC SPI chips).  An explicit list
     * replaces the board defaults the SoC attached during boot; the mote
     * kind decides whether its board can take one. */
    if (node_cfg_src && idx < node_cfg_src->node_count &&
        node_cfg_src->nodes[idx].has_peripherals) {
        const sim_node_config_t *nc = &node_cfg_src->nodes[idx];
        int prc = kind->configure_peripherals
                ? kind->configure_peripherals(node, nc->peripherals,
                                              nc->peripheral_count,
                                              &mixed_mote_env)
                : 1;
        if (prc < 0) {
            /* Booted, but cannot run as configured: release it, as a
             * failed boot does, so the caller holds no live platform. */
            mote_store[idx].ops->destroy(&mote_store[idx]);
            return -1;
        }
        if (prc > 0)
            fprintf(stderr, "Node %d: 'peripherals' ignored — board %s has no SPI chip support\n",
                    node_id, node->board->label);
    }

    /* M9.3/9.4: radio endpoint ops + delivery mode onto the bus.  Done
     * here (not in a one-shot loop in main) so reboots and dynamically
     * added motes stay registered.  Strictly after boot — js_node_start
     * can TX during script init(), which historically happens before
     * radio registration (§3.17). */
    kind->register_radio(node, idx, &radio_bus);
    return 0;
}

/* (M15 destroy/reset_time + M16 ui_radio_state/ui_leds/get_interface
 * adapters for MSP430/ARM moved to src/motes/{msp430,arm}_elf_mote.c —
 * M38.  The native/JS equivalents live in their modules — M19/M20.) */

static void destroy_node(int idx) {
    sim_mote_t *m = &mote_store[idx];
    m->ops->destroy(m);
}

/* The mote of a slot whose boot failed: no platform behind it.  It reads as
 * caught up with no work, takes nothing, and destroying it is a no-op. */
static int64_t no_mote_now(const sim_mote_t *m) { (void)m; return sim_runtime_now_ns(&sim_rt); }
static int64_t no_mote_zero(const sim_mote_t *m) { (void)m; return 0; }
static uint32_t no_mote_freq(const sim_mote_t *m) { (void)m; return 0; }
static int64_t no_mote_execute(sim_mote_t *m, int64_t now_ns) { (void)m; (void)now_ns; return INT64_MAX; }
static void no_mote_step(sim_mote_t *m, int64_t target) { (void)m; (void)target; }
static int no_mote_serial(sim_mote_t *m, const uint8_t *buf, int len) { (void)m; (void)buf; (void)len; return 0; }
static void no_mote_destroy(sim_mote_t *m) { (void)m; }
static void no_mote_reset_time(sim_mote_t *m, int64_t now_ns) { (void)m; (void)now_ns; }
static void *no_mote_interface(sim_mote_t *m, int iface) { (void)m; (void)iface; return NULL; }
static int no_mote_frame(sim_mote_t *m, const uint8_t *frame, int len, int64_t now_ns,
                         int sender_idx) {
    (void)m; (void)frame; (void)len; (void)now_ns; (void)sender_idx; return 0;
}
static const sim_mote_ops_t no_mote_ops = {
    .kind          = "NONE",
    .sim_time_ns   = no_mote_now,
    .cycles        = no_mote_zero,
    .freq_hz       = no_mote_freq,
    .instructions  = no_mote_zero,
    .execute       = no_mote_execute,
    .step_until    = no_mote_step,
    .serial_input  = no_mote_serial,
    .destroy       = no_mote_destroy,
    .reset_time    = no_mote_reset_time,
    .get_interface = no_mote_interface,
    .receive_frame = no_mote_frame,
};

/* A configured slot whose boot failed after init_node began on it.  The old
 * mote is gone and the boot released what it allocated, so nothing may
 * reach the slot's platform again: not the kernel, the radio bus, the UI,
 * the diagnostics or the teardown.  The slot keeps its id and position and
 * stays removed; a later reboot that succeeds revives it. */
static void retire_failed_slot(int idx) {
    sim_cancel_mote_events(&sim_rt, idx);
    sim_runtime_bump_mote_generation(&sim_rt, idx);
    sim_radio_bus_reset_node(&radio_bus, idx);
    sim_radio_bus_register(&radio_bus, idx, NULL, NULL, SIM_RADIO_DELIVERY_NONE, 0);
    memset(&nodes[idx].plat, 0, sizeof(nodes[idx].plat));
    nodes[idx].type = NODE_NONE;
    node_start_ns[idx] = INT64_MAX;
    register_node_mote(idx, &no_mote_ops);
}

/* --- Reboot node (destroy + reinitialize) --- */

static int reboot_node(int idx) {
    int node_id = nodes[idx].id;
    int type_idx = node_type_of[idx];
    /* Copy firmware path before destroy — init_node's memset would zero it */
    char fw[256], sfw[256];
    snprintf(fw, sizeof(fw), "%s", nodes[idx].firmware_path);
    snprintf(sfw, sizeof(sfw), "%s", nodes[idx].secure_firmware_path);

    /* Clear RF state for this node */
    memset(&rf_pending[idx], 0, sizeof(rf_pending[idx]));
    memset(&emu_rx_queue[idx], 0, sizeof(emu_rx_queue[idx]));
    memset(&tx_cap[idx], 0, sizeof(tx_cap[idx]));
    sim_cancel_mote_events(&sim_rt, idx);
    sim_runtime_bump_mote_generation(&sim_rt, idx);
    sim_radio_bus_reset_node(&radio_bus, idx);
    emu_rx_end_ns[idx] = 0;
    sim_radio_bus_asm_reset(&tx_asm[idx]);

    /* Destroy and reinitialize.  init_node bumps generation again — fine;
     * what matters is that any events queued between this point and the
     * old slot's last activity are guaranteed to miss the new generation. */
    emit_mote_obs(idx, SIM_OBS_MOTE_REMOVED);
    destroy_node(idx);
    int rc = init_node(idx, fw, sfw, node_id, type_idx);
    if (rc == INIT_NODE_NO_BOARD) {
        /* init_node returned before touching the slot, but the old mote
         * is already destroyed. */
        nodes[idx].id = node_id;
        snprintf(nodes[idx].firmware_path, sizeof(nodes[idx].firmware_path), "%s", fw);
        snprintf(nodes[idx].secure_firmware_path, sizeof(nodes[idx].secure_firmware_path),
                 "%s", sfw);
    }
    if (rc != 0) {
        retire_failed_slot(idx);
        fprintf(stderr, "node %d: reboot failed; the node is removed\n", node_id);
    } else {
        /* The power states are resynced by ctl_start, which follows (the
         * slot's gate is still the old life's here). */
        emit_mote_obs(idx, SIM_OBS_MOTE_ADDED);
    }
    return rc;
}

/* ============================================================
 * sim_control adapters — the runner's primitives behind the one
 * mutation API (include/sim/sim_control.h).  Each wraps exactly one of
 * the statics above; the policy (reboot = reboot+start, send = inject+
 * wake, add = init+counts+position) lives in src/sim/sim_control.c and
 * is shared by the JSON/JS action executors, the WebSocket UI and the
 * shell.  node_count is a local of run_mixed_multinode_test, hence the
 * pointer.
 * ============================================================ */
static sim_control_t sim_ctl;
static int *ctl_node_count_ptr = NULL;

static int ctl_node_count(void *u) {
    (void)u;
    return ctl_node_count_ptr ? *ctl_node_count_ptr : num_nodes;
}
static bool ctl_describe(void *u, int idx, sim_control_node_info_t *o) {
    (void)u;
    if (idx < 0 || idx >= ctl_node_count(NULL)) return false;
    o->index       = idx;
    o->id          = nodes[idx].id;
    o->type        = node_type_str(idx);
    o->board       = nodes[idx].board ? nodes[idx].board->name : NULL;
    o->firmware    = nodes[idx].firmware_path;
    o->secure_firmware = nodes[idx].secure_firmware_path;
    o->x           = radio_medium.nodes[idx].x;
    o->y           = radio_medium.nodes[idx].y;
    o->start_ns    = node_start_ns[idx];
    o->removed     = node_start_ns[idx] == INT64_MAX;
    o->active      = node_active(idx) != 0;
    o->sim_time_ns = node_sim_time_ns(idx);
    o->cycles      = node_cycles(idx);
    o->instructions = node_instructions(idx);
    o->clock_deviation = nodes[idx].clock_deviation;
    o->freq_hz     = node_freq(idx);
    return true;
}
static int ctl_inject(void *u, int idx, const uint8_t *buf, int len) {
    (void)u;
    return inject_serial(idx, buf, len);
}
static void ctl_set_position(void *u, int idx, double x, double y) {
    (void)u;
    radio_medium_set_position(&radio_medium, idx, x, y);
    radio_medium_compute_neighbors(&radio_medium);
}
static int ctl_reboot(void *u, int idx) {
    (void)u;
    return reboot_node(idx);
}
static void ctl_start(void *u, int idx) {
    (void)u;
    int64_t now = sim_runtime_now_ns(&sim_rt);
    /* Re-seed the mote clock to current time so stepping resumes
     * correctly (M15 op), then open the start gate.  Never rewind it: a
     * node started before its own boot time (an `add` at t=0) keeps its
     * post-boot clock, like the configured nodes, instead of sleeping
     * through the events its boot already queued. */
    int64_t mote_now = mote_store[idx].ops->sim_time_ns
        ? mote_store[idx].ops->sim_time_ns(&mote_store[idx]) : 0;
    mote_store[idx].ops->reset_time(&mote_store[idx], now > mote_now ? now : mote_now);
    node_start_ns[idx] = now;
    power_resync_node(idx);
}
static void ctl_remove(void *u, int idx) {
    (void)u;
    /* Stop node: set start_ns to far future so it's never active */
    node_start_ns[idx] = INT64_MAX;
    emit_mote_obs(idx, SIM_OBS_MOTE_REMOVED);
}
static int ctl_add(void *u, const char *fw, const char *sfw, int node_id,
                   const char *type_name) {
    (void)u;
    int nc = ctl_node_count(NULL);
    if (nc >= MAX_NODES) return -1;
    int rc = init_node(nc, fw, sfw, node_id, mote_type_index(type_name));
    if (rc == INIT_NODE_NO_BOARD) return -1;     /* the slot was not touched */
    if (rc != 0) {
        /* init_node registered the slot before boot failed (boot already
         * freed its platform): unregister it so nothing reaches a dead
         * mote, and drop anything it scheduled. */
        sim_cancel_mote_events(&sim_rt, nc);
        sim_runtime_bump_mote_generation(&sim_rt, nc);
        sim_runtime_register_mote(&sim_rt, nc, NULL);
        return -1;
    }
    nc++;
    if (ctl_node_count_ptr) *ctl_node_count_ptr = nc;
    num_nodes = nc;
    radio_medium.node_count = nc;
    radio_medium_compute_neighbors(&radio_medium);
    emit_mote_obs(nc - 1, SIM_OBS_MOTE_ADDED);
    /* A new slot's gate is open (0) until ctl_start sets it: an add
     * without the start flag still runs, so its states start now;
     * ctl_start, when it follows, resyncs them at the same time. */
    power_resync_node(nc - 1);
    return nc - 1;
}
static const char *ctl_firmware_for_type(void *u, const char *type_name,
                                         const char **secure_firmware) {
    (void)u;
    if (secure_firmware) *secure_firmware = NULL;
    if (!node_cfg_src || !type_name) return NULL;
    for (int i = 0; i < node_cfg_src->mote_type_count; i++) {
        if (strcmp(node_cfg_src->mote_types[i].name, type_name) == 0 &&
            node_cfg_src->mote_type_firmware[i][0]) {
            if (secure_firmware)
                *secure_firmware = node_cfg_src->mote_type_secure_firmware[i];
            return node_cfg_src->mote_type_firmware[i];
        }
    }
    return NULL;
}
static void *ctl_get_interface(void *u, int idx, int iface) {
    (void)u;
    if (idx < 0 || idx >= ctl_node_count(NULL)) return NULL;
    sim_mote_t *m = &mote_store[idx];
    return m->ops->get_interface ? m->ops->get_interface(m, iface) : NULL;
}
/* --save-config / shell `save-config`: write the configuration that is
 * actually running — live node positions, nodes added or removed, the
 * effective seed and duration — as canonical YAML, then load it back to
 * prove the save is usable.  Returns 0 on success. */
static const sim_normalized_config_t *g_live_config = NULL;  /* the runner's config local */
static const char *g_config_path = NULL;
static int g_save_timeout_ms = 0;
/* Shell/script runs have no fixed duration: save the time actually run. */
static int g_save_elapsed = 0;
static int64_t g_sim_start_ns = 0;
static bool mote_name_taken(const sim_normalized_config_t *live, const char *name, int upto) {
    for (int t = 0; t < upto; t++)
        if (strcmp(live->mote_types[t].name, name) == 0) return true;
    return false;
}

/* Name node `n` by a mote type of `live` carrying `board` for its images,
 * adding one ("<stem>-<board>") if no earlier node made it. */
static void save_board_type(sim_normalized_config_t *live, sim_node_config_t *n,
                            const char *board) {
    int t;
    for (t = 0; t < live->mote_type_count; t++) {
        const sim_mote_type_t *mt = &live->mote_types[t];
        if (strcmp(mt->board, board) == 0 && strcmp(mt->firmware, n->firmware) == 0 &&
            strcmp(mt->secure_firmware, n->secure_firmware) == 0) break;
    }
    if (t == live->mote_type_count) {
        if (t >= SIM_MAX_MOTE_TYPES) return;      /* the check below says so */
        sim_mote_type_t *mt = &live->mote_types[t];
        memset(mt, 0, sizeof(*mt));
        const char *base = strrchr(n->firmware, '/');
        char stem[64];
        snprintf(stem, sizeof(stem), "%s", base ? base + 1 : n->firmware);
        char *dot = strrchr(stem, '.');
        if (dot && dot != stem) *dot = '\0';
        snprintf(mt->name, sizeof(mt->name), "%.40s-%.20s", stem, board);
        for (int k = 2; mote_name_taken(live, mt->name, t); k++)
            snprintf(mt->name, sizeof(mt->name), "%.40s-%.16s-%d", stem, board, k);
        snprintf(mt->board, sizeof(mt->board), "%s", board);
        snprintf(mt->firmware, sizeof(mt->firmware), "%s", n->firmware);
        snprintf(mt->secure_firmware, sizeof(mt->secure_firmware), "%s", n->secure_firmware);
        snprintf(live->mote_type_firmware[t], sizeof(live->mote_type_firmware[t]), "%s",
                 n->firmware);
        snprintf(live->mote_type_secure_firmware[t], sizeof(live->mote_type_secure_firmware[t]),
                 "%s", n->secure_firmware);
        live->mote_type_count++;
    }
    snprintf(n->type_name, sizeof(n->type_name), "%s", live->mote_types[t].name);
}

/* The configuration that is running right now, as a loadable config:
 * --save-config writes it, --run-dir records it (config.effective.yaml and
 * the replay's base).  slot_of, if given, receives each saved node's slot. */
static void build_live_config(sim_normalized_config_t *live, int timeout_ms,
                              int *slot_of) {
    const sim_normalized_config_t *config = g_live_config;
    int config_loaded = node_cfg_src != NULL;
    int nc = ctl_node_count(NULL);
    *live = *config;
    live->timeout_ms = timeout_ms;
    if (radio_medium.type == RADIO_MEDIUM_UDGM &&
        (config->medium_type == 1 || !config->medium_name[0])) {
        live->medium_type = 1;
        snprintf(live->medium_name, sizeof(live->medium_name), "udgm");
        live->tx_range           = radio_medium.udgm.tx_range;
        live->interference_range = radio_medium.udgm.interference_range;
        live->success_ratio_tx   = radio_medium.udgm.success_ratio_tx;
        live->success_ratio_rx   = radio_medium.udgm.success_ratio_rx;
    }
    live->node_count = 0;
    for (int i = 0; i < nc && live->node_count < MAX_SIM_NODES; i++) {
        if (node_start_ns[i] == INT64_MAX) continue;      /* removed */
        if (slot_of) slot_of[live->node_count] = i;
        sim_node_config_t *n = &live->nodes[live->node_count++];
        int from_cfg = config_loaded && i < config->node_count;
        memset(n, 0, sizeof(*n));
        snprintf(n->firmware, sizeof(n->firmware), "%s",
                 from_cfg ? config->nodes[i].firmware : nodes[i].firmware_path);
        snprintf(n->secure_firmware, sizeof(n->secure_firmware), "%s",
                 from_cfg ? config->nodes[i].secure_firmware
                          : nodes[i].secure_firmware_path);
        n->id = nodes[i].id;
        n->x = radio_medium.nodes[i].x;
        n->y = radio_medium.nodes[i].y;
        n->has_position = (from_cfg && config->nodes[i].has_position) ||
                          n->x != 0.0 || n->y != 0.0;
        /* What the node is now: its own type, its clock as last set.  The
         * descriptive fields come from its config entry, by slot (a removed
         * node before it does not shift them). */
        n->clock_deviation = nodes[i].clock_deviation;
        if (n->clock_deviation == 0.0) n->clock_deviation = 1.0;
        if (from_cfg) {
            snprintf(n->name, sizeof(n->name), "%s", config->nodes[i].name);
            snprintf(n->meta, sizeof(n->meta), "%s", config->nodes[i].meta);
        }
        int t = node_type_of[i];
        if (t >= 0 && config->mote_types[t].name[0]) {
            snprintf(n->type_name, sizeof(n->type_name), "%s", config->mote_types[t].name);
        } else if (nodes[i].board && nodes[i].board->name) {
            /* No type, and a board its file name does not give (--board, a
             * variant): a type that says so, shared by nodes alike. */
            const sim_board_desc_t *by_ext = sim_board_for_path(n->firmware);
            if (!by_ext || !by_ext->name || strcmp(by_ext->name, nodes[i].board->name) != 0)
                save_board_type(live, n, nodes[i].board->name);
        }
        if (from_cfg && config->nodes[i].has_peripherals) {
            n->has_peripherals  = 1;
            n->peripheral_count = config->nodes[i].peripheral_count;
            memcpy(n->peripherals, config->nodes[i].peripherals, sizeof(n->peripherals));
        }
    }
}

static int save_live_config(const char *path, int timeout_ms, int64_t sim_ns,
                            int for_page) {
    static sim_normalized_config_t live;
    int slot_of[MAX_SIM_NODES];               /* saved node -> slot, for the check */
    build_live_config(&live, timeout_ms, slot_of);
    /* The config's own relative paths stay relative: to the file written,
     * or for the page's Save (whose file is temporary) to the config. */
    char rel_dir[PATH_MAX];
    snprintf(rel_dir, sizeof(rel_dir), "%s", for_page && g_config_path ? g_config_path : path);
    char *sl = strrchr(rel_dir, '/');
    if (sl) { if (sl == rel_dir) sl[1] = '\0'; else *sl = '\0'; }
    else snprintf(rel_dir, sizeof(rel_dir), ".");
    char rel_abs[PATH_MAX];                  /* for the header: a full path */
    if (!realpath(rel_dir, rel_abs)) snprintf(rel_abs, sizeof(rel_abs), "%s", rel_dir);
    char header[PATH_MAX + 512];
    snprintf(header, sizeof(header),
             "saved by cooja-ng %s at simulated time %.3f s\nfrom: %s\n"
             "positions and node list are the live state at save time%s%s",
             CSIM_VERSION, (double)sim_ns / 1e9,
             g_config_path ? g_config_path : "(firmware arguments)",
             for_page && live.rel_path_count ? "\nrelative file paths are relative to: " : "",
             for_page && live.rel_path_count ? rel_abs : "");
    FILE *sf = fopen(path, "w");
    int save_rc = sf ? sim_config_write_yaml(&live, sf, header, rel_dir) : -1;
    if (sf) fclose(sf);
    if (save_rc == 0) {
        /* The saved file must load back, or the save is worthless. */
        static sim_normalized_config_t check;
        if (sim_config_load(&check, path) != 0) {
            fprintf(stderr, "--save-config: %s was written but does not load back\n",
                    path);
            save_rc = -1;
        } else {
            /* ...and give every node the board it runs on now. */
            for (int k = 0; k < check.node_count && k < live.node_count && save_rc == 0; k++) {
                const sim_node_config_t *cn = &check.nodes[k];
                const char *b = NULL;
                for (int t = 0; t < check.mote_type_count; t++)
                    if (strcmp(check.mote_types[t].name, cn->type_name) == 0 &&
                        check.mote_types[t].board[0]) b = check.mote_types[t].board;
                char err[512];
                const sim_board_desc_t *got = sim_board_resolve(cn->firmware, b, err, sizeof(err));
                const sim_board_desc_t *want = nodes[slot_of[k]].board;
                if (!got || !want || got->kind != want->kind ||
                    (got->name != want->name &&
                     (!got->name || !want->name || strcmp(got->name, want->name) != 0))) {
                    fprintf(stderr, "--save-config: %s would run node %d as %s, not %s\n",
                            path, cn->id, got ? got->label : err, want ? want->label : "?");
                    save_rc = -1;
                }
            }
            sim_config_free(&check);
            if (!for_page && save_rc == 0)   /* the page's file is temporary */
                printf("Saved config: %s (%d nodes)\n", path, live.node_count);
        }
    } else {
        fprintf(stderr, "--save-config: cannot write %s\n", path);
    }
    return save_rc;
}
static void ctl_stats(void *u, sim_control_stats_t *o) {
    (void)u;
    o->rf_bytes        = rf_byte_count;
    o->uart_bytes      = uart_byte_count;
    o->frames          = (long)radio_medium.next_frame_id + stat_rf_frames;
    o->frames_collided = radio_bus.stats.frame_collided;
    o->rx_dropped      = radio_bus.stats.rx_dropped;
}

/* --run-dir: write config.effective.yaml (what is about to run) and keep the
 * same configuration, scheduled actions stripped, for scenario.replay.yaml —
 * there every action lives in `actions`, so a replay never applies one twice.
 * Called once, after the nodes exist and before simulated time advances. */
static int run_dir_write_effective_config(int timeout_ms) {
    static sim_normalized_config_t live;
    build_live_config(&live, timeout_ms, NULL);
    char path[1024], header[256];
    run_dir_path(&g_run_dir, "config.effective.yaml", path, sizeof(path));
    snprintf(header, sizeof(header),
             "effective configuration of this run, written by cooja-ng %s\nfrom: %s",
             CSIM_VERSION, g_config_path ? g_config_path : "(firmware arguments)");
    FILE *f = fopen(path, "w");
    int rc = f ? sim_config_write_yaml(&live, f, header, NULL) : -1;   /* paths as stored */
    if (f && fclose(f) != 0) rc = -1;
    if (rc != 0) {
        fprintf(stderr, "--run-dir: cannot write %s\n", path);
        return -1;
    }
    live.test.action_count = 0;
    size_t len = 0;
    FILE *m = open_memstream(&g_run_dir.replay_config, &len);
    if (!m) return -1;
    rc = sim_config_write_yaml(&live, m, NULL, NULL);
    fclose(m);
    return rc;
}

/* sim_control's action recorder: every mutation, whoever asked for it, lands
 * in scenario.replay.yaml; the applied ones are events too. */
static void run_dir_on_action(void *user, const sim_control_action_t *a) {
    (void)user;
    char args[384] = "", esc[300];
    if (strcmp(a->name, "move") == 0) {
        snprintf(args, sizeof(args), "{\"x\": %.17g, \"y\": %.17g}", a->x, a->y);
    } else if (a->data) {
        char raw[257];
        int n = a->len < 256 ? a->len : 256;
        memcpy(raw, a->data, (size_t)n);
        raw[n] = '\0';
        run_dir_json_string(esc, sizeof(esc), raw);
        snprintf(args, sizeof(args), "{\"data\": \"%s\"}", esc);
    } else if (a->firmware) {
        run_dir_json_string(esc, sizeof(esc), a->firmware);
        snprintf(args, sizeof(args), "{\"firmware\": \"%s\", \"x\": %.17g, \"y\": %.17g}",
                 esc, a->x, a->y);
    }
    int64_t now = sim_runtime_now_ns(&sim_rt);
    int seq = run_dir_record_action(&g_run_dir, now, a->name, a->node_id,
                                    a->applied, args);
    if (seq >= 0 && a->applied)
        json_export_action(&json_export_svc, now, a->node_id, a->name, seq, args);
}

static int ctl_save_config(void *u, const char *path, int for_page) {
    (void)u;
    int64_t now = sim_runtime_now_ns(&sim_rt);
    int ms = g_save_elapsed ? (int)((now - g_sim_start_ns) / MS_TO_NS) : g_save_timeout_ms;
    if (ms <= 0) ms = g_save_timeout_ms;   /* saved before time advanced */
    return save_live_config(path, ms, now, for_page);
}
/* sim_control is initialized once per process, by whichever client comes
 * first (the shell, before the restart label; otherwise the UI block after
 * it).  A second init on a UI restart would memset the speed ratio, the
 * pause state and any pending console bytes. */
static void ctl_init_once(int *node_count_ptr);

static char g_pcap_path[512];
static int ctl_pcap(void *u, const char *path) {
    (void)u;
    if (!path) { pcap_service_close(&pcap_svc); return 0; }
    /* Open the new file first, so a path that cannot be written leaves the
     * running capture alone; say when an existing file is replaced. */
    if (access(path, F_OK) == 0) printf("  PCAP: replacing %s\n", path);
    char next[sizeof(g_pcap_path)];
    snprintf(next, sizeof(next), "%s", path);
    pcap_service_t fresh;
    memset(&fresh, 0, sizeof(fresh));
    if (pcap_service_open(&fresh, next) != 0) return -1;
    pcap_service_close(&pcap_svc);
    snprintf(g_pcap_path, sizeof(g_pcap_path), "%s", next);
    pcap_svc.writer = fresh.writer;
    pcap_svc.path = g_pcap_path;
    return 0;
}
static void ctl_set_clock_deviation(void *u, int idx, double deviation) {
    (void)u;
    if (idx >= 0 && idx < ctl_node_count(NULL)) nodes[idx].clock_deviation = deviation;
}
/* Restart requested by the shell (the UI has its own flag). */
static bool g_restart_requested = false;
static void ctl_restart(void *u) {
    (void)u;
    g_restart_requested = true;
}

/* A test verdict (JSON steps or a JS script) ends the run, except with the
 * web UI on: there it does not, as -t does not, and the viewer keeps the
 * network until the UI ends it (close, restart, --wall-timeout).  The
 * verdict is said once when decided; the report still comes at the end.
 * A cngsim --ui run also pauses on it (cli_hold_after_verdict). */
static bool verdict_ends_run(bool ui_active, int verdict, bool *noted,
                             int64_t sim_ns) {
    if (!ui_active) return true;
    if (!*noted) {
        *noted = true;
        if (!cli_hold_after_verdict(sim_ns, verdict))
            printf("  --ui: test %s at %lld ms; the run continues\n",
                   verdict > 0 ? "passed" : "failed",
                   (long long)(sim_ns / MS_TO_NS));
    }
    return false;
}
/* --ui-bind ADDR; NULL = loopback.  File scope because the shell's "ui"
 * command starts the UI mid-run and must listen where --ui would have. */
static const char *g_ui_bind = NULL;
/* --ui-edit: let a UI on --ui-bind change the simulation too (on loopback
 * it always may). */
static bool g_ui_edit = false;

/* Tell the UI what it may offer: editing (on loopback, or --ui-edit), and
 * the mote types Add node can create — the config's named types, else one
 * per distinct firmware image the nodes run, named by its file name. */
static void ui_apply_setup(void) {
    static char name_buf[SIM_MAX_MOTE_TYPES][64];
    const char *names[SIM_MAX_MOTE_TYPES], *fw[SIM_MAX_MOTE_TYPES],
               *sfw[SIM_MAX_MOTE_TYPES];
    int n = 0;
    if (node_cfg_src && node_cfg_src->mote_type_count > 0) {
        for (int t = 0; t < node_cfg_src->mote_type_count && n < SIM_MAX_MOTE_TYPES; t++) {
            const sim_mote_type_t *mt = &node_cfg_src->mote_types[t];
            const char *f = mt->firmware[0] ? mt->firmware
                                            : node_cfg_src->mote_type_firmware[t];
            if (!f[0]) continue;
            const char *base = strrchr(f, '/');
            snprintf(name_buf[n], sizeof(name_buf[n]), "%s",
                     mt->name[0] ? mt->name : (base ? base + 1 : f));
            names[n] = name_buf[n];
            fw[n] = f;
            /* a v1 config's mote types fill only the index-keyed table */
            sfw[n] = mt->secure_firmware[0] ? mt->secure_firmware
                                            : node_cfg_src->mote_type_secure_firmware[t];
            n++;
        }
    } else {
        int nc = ctl_node_count(NULL);
        for (int i = 0; i < nc && n < SIM_MAX_MOTE_TYPES; i++) {
            const char *f = nodes[i].firmware_path;
            if (!f[0]) continue;
            int seen = 0;
            for (int k = 0; k < n; k++)
                if (strcmp(fw[k], f) == 0) seen = 1;
            if (seen) continue;
            const char *base = strrchr(f, '/');
            snprintf(name_buf[n], sizeof(name_buf[n]), "%s", base ? base + 1 : f);
            names[n] = name_buf[n];
            fw[n] = f;
            sfw[n] = nodes[i].secure_firmware_path;
            n++;
        }
    }
    ui_service_set_setup(&ui_svc, ws_server_bind_is_loopback(g_ui_bind) || g_ui_edit,
                         n, names, fw, sfw);
}

static bool cli_hold_after_verdict(int64_t sim_ns, int result) {
    if (!csim_cli_hold_verdict || !ui_service_active(&ui_svc)) return false;
    if (!cli_verdict_held) {
        cli_verdict_held = true;
        sim_control_pause(&sim_ctl);
        printf("Checks %s at %.3f s: paused (Play runs on, Ctrl-C ends the run)\n",
               result > 0 ? "passed" : "failed", (double)sim_ns / 1e9);
        fflush(stdout);
    }
    return true;
}
static int ctl_start_ui(void *u, int port, char *url, size_t urlsz) {
    (void)u;
    if (ui_service_active(&ui_svc)) return -1;
    if (!ui_service_start(&ui_svc, g_ui_bind, port, node_states, prev_node_states,
                          node_last_tx_ns, prev_last_tx_ns, &radio_medium,
                          &timeline_svc.tl, ctl_node_count_ptr, ui_describe_node,
                          &sim_ctl))
        return -1;
    ui_svc.rt = &sim_rt;
    ui_apply_setup();
    shell_svc.external_resume = true;
    ws_server_url(g_ui_bind, port, url, urlsz);
    return 0;
}
static int ctl_set_input_pin(void *u, int idx, int port, int pin, int level) {
    (void)u;
    if (idx < 0 || idx >= ctl_node_count(NULL)) return -1;
    sim_mote_t *m = &mote_store[idx];
    return m->ops->set_input_pin ? m->ops->set_input_pin(m, port, pin, level) : -1;
}
static int ctl_button_pin(void *u, int idx, int *port, int *pin, bool *active_low) {
    (void)u;
    if (idx < 0 || idx >= ctl_node_count(NULL)) return -1;
    const sim_mote_t *m = &mote_store[idx];
    return m->ops->button_pin ? m->ops->button_pin(m, port, pin, active_low) : -1;
}
static bool ctl_leds(void *u, int idx, uint8_t leds[3]) {
    (void)u;
    if (idx < 0 || idx >= ctl_node_count(NULL)) return false;
    const sim_mote_t *m = &mote_store[idx];
    if (!m->ops->ui_leds) return false;
    m->ops->ui_leds(m, leds);
    return true;
}
static const sim_control_ops_t ctl_ops = {
    .user              = NULL,
    .node_count        = ctl_node_count,
    .describe          = ctl_describe,
    .inject_serial     = ctl_inject,
    .set_position      = ctl_set_position,
    .reboot            = ctl_reboot,
    .start             = ctl_start,
    .remove            = ctl_remove,
    .add               = ctl_add,
    .firmware_for_type = ctl_firmware_for_type,
    .get_interface     = ctl_get_interface,
    .save_config       = ctl_save_config,
    .stats             = ctl_stats,
    .pcap              = ctl_pcap,
    .set_clock_deviation = ctl_set_clock_deviation,
    .restart           = ctl_restart,
    .start_ui          = ctl_start_ui,
    .set_input_pin     = ctl_set_input_pin,
    .button_pin        = ctl_button_pin,
    .leds              = ctl_leds,
};

static void ctl_init_once(int *node_count_ptr) {
    static bool done = false;
    ctl_node_count_ptr = node_count_ptr;
    if (done) return;
    sim_control_init(&sim_ctl, &sim_rt, &ctl_ops);
    done = true;
}

/* --- Simulation step for one node ---
 *
 * Used by the main time-stepping loop to advance a node's CPU. Do NOT
 * call this from chip-driver code or the
 * per-byte RX delivery path — that's a code smell indicating the chip
 * driver is missing a host->schedule_ns() call. The simulator is
 * event-driven: chip drivers must put state-change side effects on
 * sim_eq so the main loop steps the receiver CPU forward naturally.
 * See docs/porting-a-device.md §8 ("Synchronous side effects in
 * chip-driver byte handlers"). */

/* (step_node_until removed — its only caller, the MSP430 baud-paced
 * serial injection, moved to msp430_elf_mote.c and calls
 * m->ops->step_until directly — M38.) */

/* (MSP430 execute tick lives in src/motes/msp430_elf_mote.c — M21,
 * exported as msp430_elf_mote_tick.) */

/* (ARM execute tick lives in src/motes/arm_elf_mote.c — M22,
 * exported as arm_elf_mote_tick.) */

/* --- Event-driven scheduling helpers (COOJA model) --- */

/* (tick_one_native / native_next_wakeup_after_tick /
 * native_has_pending_work live in src/motes/native_cooja_mote.c —
 * M20.  native_had_tx[] became node->native_had_tx.) */

/* GDB stub state (M37: owned by the gdb service).  The ARM execute slice
 * polls each CPU's own cpu->gdb_stub back-pointer (set by the service at
 * attach), so the runner no longer indexes stub storage by slot. */
static gdb_service_t gdb_svc;

/* (schedule_emulated_wakeup removed — its only caller, the MSP430 serial
 * injection, moved to msp430_elf_mote.c and calls sim_radio_bus_wake_mote
 * directly — M38.) */

/* (node_next_wakeup_ns removed in M12 — dead since the M10 kernel pump;
 * the per-arch lead computation lives on in the sched_hint_ns ops.) */

/* (M12 step_until / execute / sched_hint_ns adapters for MSP430/ARM moved
 * to src/motes/{msp430,arm}_elf_mote.c — M38; the ARM execute carries the
 * cpu->gdb_stub poll, M37.  Native/JS equivalents are in their modules,
 * M19/M20.) */

/* --- Channel synchronization ---
 *
 * Emulated nodes (MSP430 / ARM) push their channel into the medium
 * synchronously through the sim_host_t.radio_set_channel adapter (CC2420
 * FSCTRL writes, CC1200 FREQ writes) and via cc2538_rfcore's
 * channel_callback observer (FREQCTRL writes). Sync_node_channels only
 * needs to handle native (Cooja-mote) nodes, which do not run an emulated
 * chip driver — their `simRadioChannel` pointer is the only source of
 * truth for the current channel selection. */
static void sync_node_channels(void) {
    for (int i = 0; i < num_nodes; i++) {
        if (nodes[i].type != NODE_NATIVE) continue;
        int ch = -1;
        if (nodes[i].plat.native.simRadioChannel)
            ch = *nodes[i].plat.native.simRadioChannel;
        radio_medium_set_channel(&radio_medium, i, ch);
    }
}

/* --- Main entry point --- */

/* Check if path ends with .json */
/* A config argument is anything with a config extension (.yaml/.yml/.json);
 * everything else is a firmware path.  One definition, in sim_config. */
static int is_json_file(const char *path) { return sim_config_is_file(path); }

/* ============================================================
 * Kernel-pump event dispatch (M10).
 *
 * sim_runtime_run_until() owns the pop/peek ordering, the now_ns
 * advance to each event's exact time, and the generation check;
 * everything below is runner-side dispatch policy per event kind.
 * Bodies move behind the mote vtable in Phase 2.
 * ============================================================ */

/* NODE_WAKEUP: tick one mote, then run the post-tick RF distribution
 * (native receiver wakeups, queued-frame drains) — the Cooja
 * requestImmediateWakeup() + connection-finish equivalents. */
static void dispatch_mote_wakeup(const sim_event_t *ev) {
    int i = ev->node_idx;
    if (i < 0 || i >= num_nodes || !node_active(i))
        return;

    int64_t ev_time = ev->time_ns;

    /* Snapshot every native's receive state, to detect frames delivered
     * during this event (ACK chains need it fresh for each event).  With no
     * native in the run — the common case — both all-nodes loops are
     * skipped: with 1 µs slices they ran once per active microsecond per
     * mote, O(N²) in the node count. */
    const bool natives = have_native;  /* one value for both loops */
    int rx_before[MAX_NODES];
    int insize_before[MAX_NODES];
    if (natives) {
        for (int r = 0; r < num_nodes; r++) {
            if (nodes[r].type == NODE_NATIVE) {
                rx_before[r] = nodes[r].plat.native.rx_queue.count;
                insize_before[r] = *nodes[r].plat.native.simInSize;
            } else {
                rx_before[r] = 0;
                insize_before[r] = 0;
            }
        }
    }

    /* M12: the per-type tick bodies live in the mote execute() ops.
     * Each op runs one Cooja-style execute slice at ev_time and returns
     * its next-wakeup time; the single schedule_if_earlier below
     * preserves any requestImmediateWakeup already queued during the
     * slice (RF delivery detection, drains). */
    sim_mote_t *m = &mote_store[i];
    nodes[i].exec_had_tx = false;
    int64_t next_ns = m->ops->execute(m, ev_time);
    if (next_ns < INT64_MAX)
        sim_schedule_mote_wakeup_if_earlier(&sim_rt, i, next_ns);

    /* RF delivery: if this node TX'd, wake the receivers that got a frame.
     * Their signal strength, which is what keeps a neighbour's CCA from
     * transmitting over this frame, is derived from the frame's on-air time
     * on the receiver's own next tick. */
    for (int r = 0; natives && r < num_nodes; r++) {
        if (r == i || !node_active(r)) continue;
        if (nodes[r].type == NODE_NATIVE) {
            bool got_frame =
                nodes[r].plat.native.rx_queue.count > rx_before[r] ||
                *nodes[r].plat.native.simInSize > insize_before[r];
            if (got_frame) {
                *nodes[r].plat.native.simReceiving = 1;
                sim_schedule_mote_wakeup_if_earlier(&sim_rt, r, ev_time);
            }
        }
    }

    /* Drain emulated RX queues. After delivery, step receivers
     * with enough cycles for the FIFOP ISR + process_run() to
     * read the RXFIFO. In Cooja, requestImmediateWakeup() gives
     * the receiver a full tick at the current sim time. We give
     * 1ms of CPU time (~4000 cycles at 4MHz) which covers ISR +
     * one process_run() iteration. */
    for (int r = 0; r < num_nodes; r++) {
        /* An empty queue drains to nothing; testing it here saves the bus
         * call, which was most of this loop's cost. */
        if (emu_rx_queue[r].count == 0) continue;
        if (!node_active(r) || nodes[r].type == NODE_NATIVE) continue;
        emu_rx_queue_drain(r);
    }

    /* (No native byte delivery here: natives are SYNC receivers, fed each
     * byte by the bus as it is sent; rf_pending is only staged for BATCH
     * receivers, so the per-native mixed_deliver_rf_bytes loop that stood
     * here never had anything to deliver.) */

    /* (debug stepping removed — was causing cascade on Node 1
     * via unguarded step_node_until on Node 2) */
}

static void mixed_dispatch_event(void *user, const sim_event_t *ev) {
    (void)user;
    /* `step N` budget (no-op unless armed).  TEST_ACTION events are the
     * script engines' own time pins, not simulation work: counting them
     * would make `step 3` mean "three of my own deadlines". */
    if (ev->kind != SIM_EV_TEST_ACTION)
        sim_control_note_event(&sim_ctl);
    switch (ev->kind) {
    case SIM_EV_TEST_ACTION:
        /* Timed test-action marker (milestone 8.3b): its sole job was
         * to make the outer time-advance land exactly on a GENERATE_MSG
         * instant.  The JS gen-msg check + action drain in the outer
         * loop run with sim_ns == marker time and inject the scripted
         * serial input on the dot. */
        return;
    case SIM_EV_RX_BYTE:
        /* Cooja-style per-byte delivery — same MspMoteTimeEvent pattern
         * for every emulated receiver (M13: type-blind). */
        deliver_rx_byte(ev);
        return;
    case SIM_EV_RADIO_TIMER:
        /* Radio-bus RF timer (M9.5): RX-stall deadline. */
        deliver_radio_timer(ev);
        return;
    case SIM_EV_NODE_WAKEUP:
        dispatch_mote_wakeup(ev);
        return;
    }
}

/* result.json `conditions`: the JSON test vocabulary in the protocol's
 * spelling — steps and validators are `expect log_contains`, fail_on
 * patterns are `invariant no_event` over log lines. */
static void run_dir_record_conditions(const sim_test_config_t *t) {
    char esc[600];
    for (int i = 0; i < t->step_count; i++) {
        run_dir_condition_t *c = run_dir_add_condition(&g_run_dir);
        if (!c) return;
        const sim_test_step_t *st = &t->steps[i];
        run_dir_json_string(esc, sizeof(esc), st->pattern);
        int o = snprintf(c->condition, sizeof(c->condition), "{\"log_contains\": {");
        if (st->node >= 0)
            o += snprintf(c->condition + o, sizeof(c->condition) - (size_t)o,
                          "\"node\": %d, ", st->node);
        snprintf(c->condition + o, sizeof(c->condition) - (size_t)o,
                 "\"text\": \"%s\", \"count\": %d}}", esc,
                 st->count > 0 ? st->count : 1);
        c->ok = json_test_svc.step_seq[i] >= 0;
        if (c->ok) { c->t_ns = json_test_svc.step_t[i]; c->seq = json_test_svc.step_seq[i]; }
    }
    for (int i = 0; i < t->validator_count; i++) {
        run_dir_condition_t *c = run_dir_add_condition(&g_run_dir);
        if (!c) return;
        const sim_test_validator_t *v = &t->validators[i];
        run_dir_json_string(esc, sizeof(esc), v->pattern);
        int o = snprintf(c->condition, sizeof(c->condition), "{\"log_contains\": {");
        if (v->node >= 0)
            o += snprintf(c->condition + o, sizeof(c->condition) - (size_t)o,
                          "\"node\": %d, ", v->node);
        snprintf(c->condition + o, sizeof(c->condition) - (size_t)o,
                 "\"text\": \"%s\", \"count\": %d}}", esc, v->min_count);
        c->ok = json_test_svc.validator_counts[i] >= v->min_count;
        if (c->ok && json_test_svc.validator_seq[i] >= 0) {
            c->t_ns = json_test_svc.validator_t[i];
            c->seq = json_test_svc.validator_seq[i];
        }
    }
    for (int i = 0; i < t->fail_on_count; i++) {
        run_dir_condition_t *c = run_dir_add_condition(&g_run_dir);
        if (!c) return;
        run_dir_json_string(esc, sizeof(esc), t->fail_on[i]);
        snprintf(c->condition, sizeof(c->condition),
                 "{\"no_event\": {\"type\": \"log\", \"text\": \"%s\"}}", esc);
        c->invariant = true;
        c->ok = json_test_svc.fail_on_hit != i;
        if (!c->ok) { c->t_ns = json_test_svc.fail_on_t; c->seq = json_test_svc.fail_on_seq; }
    }
}

static void run_dir_record_pending(const sim_test_action_t *act) {
    static const char *const names[] = { "?", "move", "send", "remove", "add", "send_all" };
    char args[384] = "", esc[300];
    if (act->type == TEST_ACTION_MOVE) {
        snprintf(args, sizeof(args), "{\"x\": %.17g, \"y\": %.17g}", act->x, act->y);
    } else if (act->type == TEST_ACTION_SEND || act->type == TEST_ACTION_SEND_ALL) {
        run_dir_json_string(esc, sizeof(esc), act->data);
        snprintf(args, sizeof(args), "{\"data\": \"%s\"}", esc);
    }
    run_dir_record_action(&g_run_dir, act->at_ms * MS_TO_NS,
                          names[act->type <= TEST_ACTION_SEND_ALL ? act->type : 0],
                          act->type == TEST_ACTION_SEND_ALL ? -1 : act->node,
                          false, args);
}

/* A run that cannot start: say why on stderr and, under --run-dir, in
 * result.json's `message` too.  Returns the exit code to return. */
static int run_invalid(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_run_dir.message, sizeof(g_run_dir.message), fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s\n", g_run_dir.message);
    return SHELL_EXIT_INVALID;
}

static int run_mixed_multinode_inner(int argc, char **argv) {
    /* Phase 1 milestone 1: initialize the sim_runtime container.  Zeros the
     * fields and sets run_state to STOPPED.  The event-queue and
     * radio-medium init still happen at their existing call sites below,
     * just through the runtime fields. */
    sim_runtime_init(&sim_rt);
    csim_radio_trace_set_clock(radio_trace_clock, &sim_rt);
    /* Phase 8 M45: build the static built-in registry from the existing
     * tables.  References boards[]/kinds[] (no data moved); the runner's
     * board/kind/service lookups route through it (M46–M50).  Populated here,
     * before the first registry lookup in the mote-store pre-bind loop. */
    csim_register_builtin_platforms(&g_registry);
    csim_register_builtin_mote_types(&g_registry);
    csim_register_builtin_media(&g_registry);   /* "udgm", "none" (Phase 11) */
    /* M48: the service catalog (name -> ops).  The built-in library services
     * ship as exported ops; the two serial-socket services are file-local to
     * the runner, so register them on top.  Populated here but unread until
     * the attach sites resolve by name (M49–M50). */
    csim_register_builtin_services(&g_registry);
    sim_registry_register_service(&g_registry, &ss_bridge_service_ops);
    sim_registry_register_service(&g_registry, &ss_extcmd_service_ops);
    /* M38: every mote kind's ops are module-owned now (the MSP430/ARM
     * adapter tables moved to src/motes/{msp430,arm}_elf_mote.c), so the
     * kind registry needs no runtime injection. */
    /* M11: pre-bind every mote slot to its node struct with a safe default
     * ops table so the node_* vtable accessors never see a NULL ops, even
     * for slots that haven't been through init_node() yet (the old type
     * switch read zeroed structs in that case). */
    for (int i = 0; i < MAX_NODES; i++) {
        mote_store[i].id = 0;
        mote_store[i].ops =
            sim_registry_mote_kind_for(&g_registry, SIM_BOARD_KIND_NATIVE)->ops;
        mote_store[i].impl = &nodes[i];
    }
    /* fd/pid fields must be -1, not 0, before any _active()/_launched()
     * check — zeroed static structs would read as live. */
    sim_serial_bridge_init(&serial_bridge);
    sim_external_command_init(&external_cmd);
    sim_rt.radio_bus = &radio_bus;
    /* M9.4: runner host hooks for the bus TX path (per-node ops register
     * in init_node via register_node_radio_ops). */
    {
        static const sim_radio_bus_host_t mixed_bus_host = {
            .user = NULL,
            .node_active = bus_host_node_active,
            .on_tx_byte = bus_host_on_tx_byte,
            .on_byte_accepted = bus_host_on_byte_accepted,
            .frame_observed = bus_host_frame_observed,
            .on_rx_frame = bus_host_on_rx_frame,
            .on_ack = bus_host_on_ack,
            .on_rx = bus_host_on_rx,
        };
        sim_radio_bus_set_host(&radio_bus, &mixed_bus_host);
        radio_bus.executing_node = -1;
    }
    /* Milestone 8.3 / M35–M36: the JS and JSON test engines consume console
     * lines off the observer stream — now each as a service on_event via the
     * host fan-out (json_test_svc, js_test_svc), so no dedicated observer
     * subscription here. */

    static const char *firmware_paths[MAX_NODES] = { NULL };
    static char firmware_bufs[MAX_NODES][256]; /* storage for config-loaded paths */
    int firmware_count = 0;
    int sim_ms = DEFAULT_SIM_MS;
    int node_count = 0;
    int sim_ms_set = 0;  /* track if -t was given (overrides config) */
    int ui_enabled = 0;
    int ui_port = 8080;
    const char *ui_record_path = NULL;   /* --ui-record FILE */
    /* Shell / run-control flags (docs/shell.md).  cli_speed < 0 = not
     * given; 0 = unpaced ("max"); > 0 = sim seconds per wall second. */
    int shell_enabled = 0;
    const char *script_path = NULL;
    int start_paused = 0;
    double wall_timeout_ms = 0;      /* --wall-timeout: 0 = none */
    double cli_speed = -1.0;
    /* Optional pcap output path (--pcap PATH) */
    const char *pcap_path = NULL;
    /* Optional plugin .so paths (--plugin PATH, repeatable) — Phase 9 M65 */
    const char *plugin_paths[16];
    int plugin_path_count = 0;
    /* Zero-initialised: `-d` and `--seed` write into it before (or without)
     * a JSON config being loaded, and several consumers below read
     * config.seed / config.startup_delay_ms on the no-config path too. */
    static sim_normalized_config_t config;  /* ~1.6 MB at SIM_MAX_NODES; cleared below */
    memset(&config, 0, sizeof(config));
    int config_loaded = 0;
    /* --seed N: overrides the config's (or .csc's) seed.  Cooja's
     * --random-seed semantics — Contiki-NG's tests/Makefile.simulation-test
     * runs each test RUNCOUNT times with seeds BASESEED.. and expects each to
     * take effect.  0 is rejected: it is the struct's "not set" value, so a
     * silent no-op is exactly the kind of green-by-accident we do not ship. */
    int seed_override = 0;
    /* --save-config PATH: at the end of the run, write the configuration
     * that was actually running — live node positions, nodes added or
     * removed by the test script, the effective seed and duration — as
     * canonical YAML.  The saved file plus its seed reproduces the run. */
    const char *save_config_path = NULL;
    const char *config_path = NULL;
    /* --idle-skip / --no-idle-skip: 1 / -1, 0 = the config decides. */
    int idle_skip_flag = 0;

    /* Argument errors are configuration errors (exit 2, docs/shell.md
     * "Exit codes"): a flag that needs a value but is given last, and an
     * option nobody recognises, both used to be silently ignored — a typo
     * like `--wall-timout 30` ran unbounded. */
    static const char *const value_flags[] = {
        "--gdb", "--pcap", "--plugin", "--renode-freq", "--seed",
        "--save-config", "--script", "--wall-timeout", "--speed",
        "--ui-bind", "--ui-record", "--run-dir", "--seeds", "-n", "-t", "-d", NULL
    };
    g_cli_board = NULL;              /* this run's own, not a previous one's */
    g_cli_image_boards = 0;
    for (int i = 0; i < argc; i++) {
        for (int k = 0; value_flags[k]; k++) {
            if (strcmp(argv[i], value_flags[k]) == 0 && i + 1 >= argc)
                return run_invalid("%s: missing value", argv[i]);
        }
        if (strcmp(argv[i], "--ui") == 0) {
            ui_enabled = 1;
            if (i + 1 < argc && argv[i+1][0] != '-') {
                ui_port = atoi(argv[++i]);
                if (ui_port <= 0) ui_port = 8080;
            }
        }
        else if (strcmp(argv[i], "--ui-record") == 0 && i + 1 < argc) {
            ui_record_path = argv[++i];
        }
        else if (strcmp(argv[i], "--ui-edit") == 0) {
            g_ui_edit = true;
        }
        else if (strcmp(argv[i], "--board") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            const char *eq = strrchr(v, '=');      /* board names have none */
            const char *name = eq ? eq + 1 : v;
            if (!sim_board_find(name)) {
                char why[512];
                sim_board_unknown_error(name, why, sizeof(why));
                fprintf(stderr, "--board: %s\n", why);
                return SHELL_EXIT_INVALID;
            }
            if (!eq) {
                g_cli_board = v;
            } else if (eq == v || (size_t)(eq - v) >= PATH_MAX ||
                       g_cli_image_boards >= MAX_CLI_IMAGE_BOARDS) {
                fprintf(stderr, "--board %s: expected NAME or FILE=NAME (at most %d)\n",
                        v, MAX_CLI_IMAGE_BOARDS);
                return SHELL_EXIT_INVALID;
            } else {
                snprintf(g_cli_image_board[g_cli_image_boards].path, PATH_MAX, "%.*s",
                         (int)(eq - v), v);
                g_cli_image_board[g_cli_image_boards++].board = name;
            }
        }
        else if (strcmp(argv[i], "--ui-bind") == 0 && i + 1 < argc) {
            /* The UI accepts commands: listening beyond loopback is opt-in. */
            g_ui_bind = argv[++i];
            if (!ws_server_bind_addr_valid(g_ui_bind)) {
                fprintf(stderr, "--ui-bind: '%s' is not an IPv4 address\n",
                        g_ui_bind);
                return SHELL_EXIT_INVALID;
            }
        }
        else if (strcmp(argv[i], "--gdb") == 0 && i + 1 < argc) {
            /* Forms accepted:
             *   --gdb 3333          attach node 0 (1-indexed: node 1) to port 3333
             *   --gdb 1:3333        attach node N=1 to port 3333
             *   --gdb 2:3334        attach node N=2 to port 3334  (can repeat) */
            const char *spec = argv[++i];
            int node = 1;
            int port;
            const char *colon = strchr(spec, ':');
            if (colon) {
                node = atoi(spec);
                port = atoi(colon + 1);
            } else {
                port = atoi(spec);
            }
            if (node >= 1 && node <= MAX_NODES && port > 0)
                gdb_svc.port[node - 1] = port;
            else
                fprintf(stderr, "--gdb: bad spec '%s' (use [node:]port)\n", spec);
        }
        else if (strcmp(argv[i], "--gdb-wait") == 0) {
            gdb_svc.wait = true;
        }
        else if (strcmp(argv[i], "--pcap") == 0 && i + 1 < argc) {
            pcap_path = argv[++i];
        }
        else if (strncmp(argv[i], "--pcap=", 7) == 0) {
            pcap_path = argv[i] + 7;
        }
        else if (strcmp(argv[i], "--plugin") == 0 && i + 1 < argc) {
            if (plugin_path_count < (int)(sizeof(plugin_paths)/sizeof(plugin_paths[0])))
                plugin_paths[plugin_path_count++] = argv[++i];
            else { fprintf(stderr, "--plugin: too many plugins\n"); i++; }
        }
        else if (strcmp(argv[i], "--renode") == 0) {
            /* --renode ADDR:MAIN:ASYNC, or bare --renode to take the
             * connection from CSIM_RENODE (what the spawn wrapper uses). */
            const char *spec = (i + 1 < argc && argv[i + 1][0] != '-')
                                   ? argv[++i] : NULL;
            int rc = spec ? renode_cosim_config_parse(&renode_svc.cfg, spec)
                          : renode_cosim_config_from_env(&renode_svc.cfg);
            if (rc != 0) {
                fprintf(stderr, spec
                        ? "--renode: expected ADDR:MAIN:ASYNC, got '%s'\n"
                        : "--renode: CSIM_RENODE is unset or malformed%s\n",
                        spec ? spec : "");
                return SHELL_EXIT_INVALID;
            }
            renode_requested = 1;
        }
        else if (strcmp(argv[i], "--renode-freq") == 0 && i + 1 < argc) {
            long long hz = atoll(argv[++i]);
            if (hz <= 0) {
                fprintf(stderr, "--renode-freq: expected a positive tick "
                                "frequency in Hz, got '%s'\n", argv[i]);
                return SHELL_EXIT_INVALID;
            }
            renode_freq_override = (uint64_t)hz;
        }
        else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            seed_override = atoi(argv[++i]);
            if (seed_override == 0) {
                fprintf(stderr, "--seed: expected a non-zero integer, got '%s'\n", argv[i]);
                return SHELL_EXIT_INVALID;
            }
        }
        else if (strncmp(argv[i], "--seed=", 7) == 0) {
            seed_override = atoi(argv[i] + 7);
            if (seed_override == 0) {
                fprintf(stderr, "--seed: expected a non-zero integer, got '%s'\n", argv[i] + 7);
                return SHELL_EXIT_INVALID;
            }
        }
        else if (strcmp(argv[i], "--save-config") == 0 && i + 1 < argc) {
            save_config_path = argv[++i];
            const char *dot = strrchr(save_config_path, '.');
            if (!dot || (strcmp(dot, ".yaml") != 0 && strcmp(dot, ".yml") != 0)) {
                fprintf(stderr, "--save-config: '%s' must end in .yaml or .yml\n",
                        save_config_path);
                return SHELL_EXIT_INVALID;
            }
        }
        else if (strcmp(argv[i], "--shell") == 0) {
            shell_enabled = 1;
        }
        else if (strcmp(argv[i], "--idle-skip") == 0) {
            idle_skip_flag = 1;
        }
        else if (strcmp(argv[i], "--no-idle-skip") == 0) {
            idle_skip_flag = -1;
        }
        else if (strcmp(argv[i], "--script") == 0 && i + 1 < argc) {
            script_path = argv[++i];
        }
        else if (strncmp(argv[i], "--script=", 9) == 0) {
            script_path = argv[i] + 9;
        }
        /* --run-dir DIR / --overwrite: claimed by run_mixed_multinode_test
         * before anything else runs, so even a bad flag leaves a result. */
        else if (strcmp(argv[i], "--run-dir") == 0 && i + 1 < argc) i++;
        else if (strncmp(argv[i], "--run-dir=", 10) == 0 ||
                 strcmp(argv[i], "--overwrite") == 0 ||
                 strcmp(argv[i], "--cpu-events") == 0) { }
        else if (strcmp(argv[i], "--paused") == 0) {
            start_paused = 1;
        }
        else if ((strcmp(argv[i], "--wall-timeout") == 0 && i + 1 < argc) ||
                 strncmp(argv[i], "--wall-timeout=", 15) == 0) {
            const char *v = argv[i][14] == '=' ? argv[i] + 15 : argv[++i];
            if (parse_wall_timeout(v, &wall_timeout_ms) != 0) {
                fprintf(stderr, "--wall-timeout: bad value '%s' "
                        "(seconds, or 500ms / 2m / 1.5s)\n", v);
                return SHELL_EXIT_INVALID;
            }
        }
        else if (strcmp(argv[i], "--realtime") == 0) {
            cli_speed = 1.0;
        }
        else if ((strcmp(argv[i], "--speed") == 0 && i + 1 < argc) ||
                 strncmp(argv[i], "--speed=", 8) == 0) {
            const char *v = argv[i][7] == '=' ? argv[i] + 8 : argv[++i];
            if (strcmp(v, "max") == 0) cli_speed = 0.0;
            else if (strcmp(v, "realtime") == 0) cli_speed = 1.0;
            else {
                char *end = NULL;
                double d = strtod(v, &end);
                if (!end || *end || d <= 0.0) {
                    fprintf(stderr, "--speed: expected a positive ratio, 'max' or 'realtime', got '%s'\n", v);
                    return SHELL_EXIT_INVALID;
                }
                cli_speed = d;
            }
        }
        else if (strcmp(argv[i], "-v") == 0) verbose = 1;
        else if (strcmp(argv[i], "-q") == 0) verbose = 0;
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            node_count = atoi(argv[++i]);
            if (node_count > MAX_NODES) {
                fprintf(stderr, "-n %d: at most %d nodes\n", node_count, MAX_NODES);
                return SHELL_EXIT_INVALID;
            }
        } else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            /* Whole milliseconds the int can hold: atoi made "abc" 0 and
             * 3000000000 a negative run that ended at once. */
            char *end;
            errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end || errno || v < 1 || v > INT_MAX) {
                fprintf(stderr, "-t %s: give whole milliseconds from 1 to %d (24.8 days)\n",
                        argv[i], INT_MAX);
                return SHELL_EXIT_INVALID;
            }
            sim_ms = (int)v;
            sim_ms_set = 1;
        } else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            /* Per-node startup delay spread (ms). Each node gets a
             * pseudo-random offset in [0, N) ms. Without this, all
             * nodes execute their boot/timer work on identical
             * simulated-clock instants, causing CSMA collisions that
             * never resolve (csim has zero hardware-level XO drift).
             * 100-1000 ms is a sensible range for RPL/CSMA tests. */
            config.startup_delay_ms = atoi(argv[++i]);
        } else if (argv[i][0] != '-') {
            if (is_json_file(argv[i])) {
                /* Load JSON config */
                if (sim_config_load(&config, argv[i]) != 0)
                    return run_invalid("%s: the configuration does not load", argv[i]);
                config_loaded = 1;
                node_cfg_src = &config;
                config_path = argv[i];
                sim_config_print(&config);
            } else {
                if (firmware_count >= MAX_NODES) {
                    fprintf(stderr, "%s: more than %d firmware images\n", argv[i], MAX_NODES);
                    return SHELL_EXIT_INVALID;
                }
                firmware_paths[firmware_count++] = argv[i];
            }
        } else {
            return run_invalid("unknown option '%s'", argv[i]);
        }
    }

    g_idle_skip = idle_skip_flag > 0 ||
                  (idle_skip_flag == 0 && config_loaded && config.idle_skip);
    /* A saved setup (--save-config, the shell's save-config) is the setup as
     * it ran: --idle-skip / --no-idle-skip override the file's key there too. */
    config.idle_skip = g_idle_skip;

    if (g_ui_bind && !ui_enabled && !shell_enabled && !script_path) {
        fprintf(stderr, "--ui-bind: no web UI to bind (add --ui, or start "
                        "one with the shell's `ui` command)\n");
        return SHELL_EXIT_INVALID;
    }
    if (start_paused && !shell_enabled && !script_path && !ui_enabled) {
        fprintf(stderr, "--paused: nothing could resume the simulation (add --shell, --script or --ui)\n");
        return SHELL_EXIT_INVALID;
    }
    /* --ui-record: create the file now, while nothing has started — a path
     * that cannot be written ends the run before it begins, and the restart
     * path (which comes back below sim_restart:) never re-opens it. */
    if (ui_record_path && !ui_service_record_open(&ui_svc, ui_record_path))
        return SHELL_EXIT_INVALID;
    /* Shell or script through a pipe: make command echo, prompts and
     * script output visible promptly.  Here, before anything has been
     * written to stdout — setvbuf after the first output is undefined. */
    if ((shell_enabled || script_path) && !isatty(STDOUT_FILENO))
        setvbuf(stdout, NULL, _IOLBF, 0);

    g_live_config = &config;
    g_config_path = config_path;

    /* If a JSON config was loaded, populate firmware_paths from it */
    if (config_loaded) {
        if (firmware_count == 0) {
            /* No CLI firmware args — use all nodes from config */
            for (int i = 0; i < config.node_count && i < MAX_NODES; i++) {
                snprintf(firmware_bufs[i], sizeof(firmware_bufs[i]),
                         "%s", config.nodes[i].firmware);
                firmware_paths[i] = firmware_bufs[i];
            }
            firmware_count = config.node_count;
        }
        if (!sim_ms_set)
            sim_ms = config.timeout_ms;
        if (node_count == 0)
            node_count = config.node_count;
    }

    if (node_count == 0)
        node_count = firmware_count;

    if (seed_override) {
        printf("  seed: %d (--seed, overrides %s)\n", seed_override,
               config.seed ? "the config's seed" : "no config seed");
        config.seed = seed_override;
    }

    if (firmware_count < 1) {
        printf("Usage: test_runner mixed-multinode <firmware1> [firmware2...] [-t ms] [-n nodes] [--seed N] [--save-config out.yaml] [-v] [-q] [--ui [port] [--ui-bind addr]] [--ui-record out.json]\n");
        printf("       test_runner mixed-multinode <config.yaml|json> [-t ms] [--seed N] [--save-config out.yaml] [-v] [-q] [--ui [port] [--ui-bind addr]] [--ui-record out.json]\n");
        printf("  Firmware types detected by extension:\n");
        printf("    .sky      -> MSP430 (Tmote Sky)\n");
        printf("    .cc2538dk -> ARM (CC2538DK)\n");
        printf("    .cooja    -> Native (Cooja mote)\n");
        printf("    .js       -> JavaScript application mote\n");
        printf("    .renode   -> Renode co-simulation device (see --renode)\n");
        printf("  --renode ADDR:MAIN:ASYNC   let Renode drive the clock (csim as slave)\n");
        printf("  --renode-freq HZ           tick frequency Renode was configured with\n");
        printf("Example:\n");
        printf("  test_runner mixed-multinode firmware/sky/udp-server.sky firmware/cooja/udp-client.cooja -t 60000\n");
        printf("  test_runner mixed-multinode configs/rpl-udp-native.json -v\n");
        return SHELL_EXIT_INVALID;
    }

    int64_t total_ns = (int64_t)sim_ms * MS_TO_NS;

    /* Every image needs a board before anything boots: an unknown
     * extension without a "board:" is a configuration error. */
    for (int i = 0; i < firmware_count; i++) {
        char board_err[512];
        int type_idx = (config_loaded && i < config.node_count)
                       ? mote_type_index(config.nodes[i].type_name) : -1;
        if (!board_for_firmware(firmware_paths[i], type_idx, board_err, sizeof(board_err))) {
            fprintf(stderr, "%s\n", board_err);
            return SHELL_EXIT_INVALID;
        }
    }

    printf("=== Mixed-Platform Multi-Node Test ===\n");
    for (int i = 0; i < firmware_count; i++) {
        /* M60: the banner label is data on the mote-kind row, not a type
         * switch — adding a platform needs no runner edit. */
        char board_err[512];
        int type_idx = (config_loaded && i < config.node_count)
                       ? mote_type_index(config.nodes[i].type_name) : -1;
        const sim_mote_kind_t *kind =
            sim_registry_mote_kind_for(&g_registry,
                board_for_firmware(firmware_paths[i], type_idx, board_err,
                                   sizeof(board_err))->kind);
        printf("Firmware[%d]: %s (%s)\n", i, firmware_paths[i],
               kind->banner_label);
    }
    printf("Nodes: %d, Simulated time: %d ms (%lld ns), Threads: 1 (sequential)\n",
           node_count, sim_ms, (long long)total_ns);
    printf("Time step: %lld ns\n\n", (long long)TIME_STEP_NS);

    num_nodes = node_count;

    /* Arm the JSON test engine BEFORE the motes boot.
     *
     * arm_elf_mote_boot / msp430_elf_mote_boot deliberately run the
     * firmware for up to 8M cycles inside init_node (see the boot-policy
     * comment there), which on a 128 MHz part is ~10 ms of simulated
     * time — long enough for a Contiki banner and a one-shot self-test
     * report to come and go.  Those console lines are emitted as
     * SIM_OBS_MOTE_LOG_LINE like any other, so with the observer
     * attached only after the boot loop they were dropped on the floor
     * and a test step waiting for boot output could never match.  The
     * nRF54L15 enc28j60-test prints its whole probe report exactly once,
     * at boot, so this is the difference between a testable firmware and
     * an untestable one.
     *
     * The service only reads lines, so arming it earlier is safe; the
     * JS-script path still starts its own engine below (the two are
     * mutually exclusive, and this pre-start is a no-op for it). */
    if (config_loaded && config.has_test && !config.has_js_script)
        json_test_service_start(&json_test_svc, &config.test);
    else
        json_test_service_start(&json_test_svc, NULL);
    /* --run-dir: the events.ndjson exporter goes first in the fan-out, so a
     * condition satisfied by a line can name the seq that line was given.
     * Radio-state tracking only adds observer events; it changes no run. */
    if (g_run_dir.active) {
        if (json_export_open(&json_export_svc, g_run_dir.events_path) != 0)
            return 4;   /* simulator_error */
        g_run_dir.events_written = true;
        json_export_svc.cpu_events = g_cpu_events;
        sim_service_attach(&sim_rt,
                           sim_registry_find_service(&g_registry, "json-export"),
                           &json_export_svc);
        /* The exact radio and CPU state streams (docs/energest.md) feed the
         * exporter's time in state; both gates change no run. */
        sim_runtime_set_radio_state_tracking(&sim_rt, true);
        sim_runtime_set_power_states(&sim_rt, true);
        json_test_svc.evidence = &json_export_svc;
        run_dir_add_metrics_writer(&g_run_dir, json_export_write_metrics, &json_export_svc);
        if (config.test.metric_count > 0) {
            if (metrics_service_start(&metrics_svc, &config.test) != 0) {
                fprintf(stderr, "metrics: %s\n", metrics_svc.error);
                snprintf(g_run_dir.message, sizeof(g_run_dir.message),
                         "metrics: %s", metrics_svc.error);
                return SHELL_EXIT_INVALID;   /* configuration_error */
            }
            sim_service_attach(&sim_rt,
                               sim_registry_find_service(&g_registry, "metrics"),
                               &metrics_svc);
            run_dir_add_metrics_writer(&g_run_dir, metrics_service_write, &metrics_svc);
        }
    }
    sim_service_attach(&sim_rt,
                       sim_registry_find_service(&g_registry, "json-test"),
                       &json_test_svc);

    /* Command shell / script engine (docs/shell.md): armed before the motes
     * boot so boot-time console lines route through its console mask, and
     * after the json-test service so fail_on/steps see a line first. */
    if (shell_enabled || script_path) {
        ctl_init_once(&node_count);
        if (shell_service_start(&shell_svc, &sim_rt, &sim_ctl, shell_enabled != 0,
                                script_path, verbose != 0) != 0)
            return SHELL_EXIT_INVALID;
        sim_service_attach(&sim_rt,
                           sim_registry_find_service(&g_registry, "shell"),
                           &shell_svc);
        /* The web UI can resume a paused run, so a script blocked while
         * paused is not a deadlock when it is up. */
        shell_svc.external_resume = ui_enabled != 0;
    }
    /* Web UI.  The speed ratio (default 10x, shared with serial-socket
     * pacing) and the pause state live in sim_control, which is initialized
     * here -- before the UI service, which is one of its clients.  Started
     * here, before the motes boot and before the GDB stubs attach: an
     * explicit --ui that cannot start is fatal, and with --gdb-wait that
     * verdict must come before the run blocks for a debugger, not after
     * the user has attached one.  The service holds pointers only, so
     * nothing it needs is settled later than this. */
    ctl_init_once(&node_count);
    if (ui_enabled && !ui_service_active(&ui_svc)) {
        if (!ui_service_start(&ui_svc, g_ui_bind, ui_port,
                              node_states, prev_node_states,
                              node_last_tx_ns, prev_last_tx_ns,
                              &radio_medium, &timeline_svc.tl,
                              &node_count, ui_describe_node, &sim_ctl)) {
            /* --ui was asked for: a run without it is not the run asked
             * for (with --ui, -t no longer ends it), so fail loudly. */
            fprintf(stderr, "--ui: cannot start the web UI on %s:%d\n",
                    g_ui_bind ? g_ui_bind : "127.0.0.1", ui_port);
            return SHELL_EXIT_INVALID;
        }
        ui_svc.rt = &sim_rt;   /* plugin UI panels source */
        ui_svc.label = ui_label_node;
    }

    /* --ui-record: the web UI's stream to a file for the browser's replay
     * player (docs/ui-replay.md).  Begun here, where a --ui server starts —
     * before the motes boot, so their first output is in it — and only on
     * this first pass (a restart finishes the recording, and it is not
     * begun again).  It observes only; with no --ui the run stays headless
     * and unpaced.  The end is set once known (ui_service_record_set_end). */
    if (ui_record_path) {
        cJSON *run = cJSON_CreateObject();
        cJSON_AddStringToObject(run, "simulator", "cooja-ng");
        cJSON_AddStringToObject(run, "version", CSIM_VERSION);
        cJSON_AddStringToObject(run, "scenario",
                                config_path ? config_path : "(firmware arguments)");
        if (config_loaded && config.title[0])
            cJSON_AddStringToObject(run, "title", config.title);
        if (config.seed)   /* the config's, or --seed's on any run */
            cJSON_AddNumberToObject(run, "seed", config.seed);
        if (!shell_enabled)   /* a shell run ends at `exit` */
            cJSON_AddNumberToObject(run, "duration_ms", sim_ms);
        char *run_json = cJSON_PrintUnformatted(run);
        cJSON_Delete(run);
        ui_svc.rt = &sim_rt;   /* plugin UI panels and frames source */
        ui_service_record_begin(&ui_svc, run_json, INT64_MAX,
                                node_states, prev_node_states,
                                node_last_tx_ns, prev_last_tx_ns,
                                &radio_medium, &timeline_svc.tl,
                                &node_count, ui_describe_node, &sim_ctl);
        free(run_json);
        ui_svc.label = ui_label_node;
    }

    /* A restart re-creates the configured nodes only; nodes added since
     * (shell `add`, JS addMote) are destroyed with the rest. */
    int base_node_count = node_count;
    /* The JS engine is set up again below the label on a restart; its
     * service is attached once (attach does not dedupe, and a second entry
     * would feed every line to the script twice). */
    bool js_svc_attached = false;
    /* The services attached below the label (gdb, pcap, timeline, the
     * serial bridge, progress, Renode, plugins) are attached on the first
     * pass only.  A restart keeps them attached and calls their on_restart
     * instead (sim_service_restart_all, where the restart is handled): they
     * were attached again on every restart, with nothing detached, until
     * the 16-slot service table was full and a plugin's attach ended the
     * run (exit 2) at the third restart. */
    bool first_pass = true;

sim_restart:
    cli_end_paused = false;
    cli_verdict_held = false;
    for (int i = 0; i < node_count; i++) {
        const char *fw = firmware_paths[i < firmware_count ? i : firmware_count - 1];
        int node_id = (config_loaded && i < config.node_count)
                      ? config.nodes[i].id : i + 1;
        const char *sfw = (config_loaded && i < config.node_count)
                          ? config.nodes[i].secure_firmware : NULL;
        int type_idx = (config_loaded && i < config.node_count)
                       ? mote_type_index(config.nodes[i].type_name) : -1;
        if (init_node(i, fw, sfw, node_id, type_idx) != 0)
            return run_invalid("Failed to initialize node %d (%s)", node_id, fw);
        nodes[i].last_execute_ns = 0;
        if (nodes[i].clock_deviation != 1.0)
            printf("  Node %d: clock deviation=%.10f\n", nodes[i].id, nodes[i].clock_deviation);
    }
    if (ui_service_active(&ui_svc))
        ui_apply_setup();      /* the nodes' images are known now */
    if (sim_ctl.sim == &sim_rt)
        sim_rt.control = &sim_ctl;   /* booted: readable again after a restart */

    /* GDB stubs (M37: the gdb service binds one TCP listener per
     * --gdb-tagged node, attaches the arch vtable, sets each cpu->gdb_stub,
     * and optionally blocks until a client connects).  Register it for
     * teardown only when configured. */
    if (gdb_service_configured(&gdb_svc)) {
        gdb_service_attach_all(&gdb_svc, &sim_rt, node_count, mote_node_id);
        if (first_pass)
            sim_service_attach(&sim_rt, sim_registry_find_service(&g_registry, "gdb"),
                               &gdb_svc);
    }

    /* PCAP capture: open the file and arm the TX hook in the frame
     * delivery path.  All frame transmissions will be captured at the
     * sender's on-air timestamp until the writer is closed at end. */
    /* M33: open the capture (prints the status line here, preserving its
     * position) and register the service for teardown safety.  A restart
     * closes whatever capture the shell left open first. */
    pcap_service_close(&pcap_svc);
    pcap_service_open(&pcap_svc, pcap_path);
    if (first_pass)
        sim_service_attach(&sim_rt, sim_registry_find_service(&g_registry, "pcap"),
                           &pcap_svc);

    /* Initialize radio medium (a restart re-initializes a used one) */
    radio_medium_destroy(&radio_medium);
    radio_medium_init(&radio_medium, node_count);

    /* Assign default positions in a circle for visualization */
    if (node_count == 1) {
        radio_medium_set_position(&radio_medium, 0, 0.0, 0.0);
    } else {
        /* Placement radius (default 18 m: two nodes 36 m apart, 72% of the
         * default 50 m range, where an nRF52840's CCA still hears the ACKs;
         * docs/radio-medium.md, "Clear channel assessment"). Override with
         * CSIM_NODE_RADIUS to put nodes within tx_range for reliable
         * single-hop links (e.g. a RIOT RPL root + node where the leaf must
         * hear the DIOs). */
        const char *rad_env = getenv("CSIM_NODE_RADIUS");
        double radius = rad_env ? atof(rad_env) : 18.0;
        for (int i = 0; i < node_count; i++) {
            double angle = 2.0 * 3.14159265 * i / node_count;
            radio_medium_set_position(&radio_medium, i,
                radius * cos(angle), radius * sin(angle));
        }
    }

    /* M72: a config naming a non-built-in medium ("lossy" etc.) is resolved
     * after plugins load.  Until then it falls through to the default-UDGM
     * setup below; suppress that default's banner so only the real medium is
     * announced.  For built-in "udgm"/"none"/no-medium configs this flag is
     * false → the path is byte-identical. */
    bool custom_medium = config_loaded && config.medium_name[0] &&
        strcmp(config.medium_name, "udgm") != 0 &&
        strcmp(config.medium_name, "none") != 0;

    if (config_loaded && config.medium_type == 1) {
        radio_medium_configure_udgm(&radio_medium,
            config.tx_range, config.interference_range,
            config.success_ratio_tx, config.success_ratio_rx);
        for (int i = 0; i < node_count; i++) {
            if (i < config.node_count && config.nodes[i].has_position)
                radio_medium_set_position(&radio_medium, i,
                    config.nodes[i].x, config.nodes[i].y);
        }
        radio_medium_compute_neighbors(&radio_medium);
        if (config.seed)
            radio_medium_set_seed(&radio_medium, (uint32_t)config.seed);
    } else if (!config_loaded || config.medium_type == 0) {
        /* Default: UDGM with tx_range covering all nodes (radius*2 + margin) */
        double default_range = (node_count > 1) ? 50.0 : 10.0;
        radio_medium_configure_udgm(&radio_medium,
            default_range, default_range * 2.0, 1.0, 1.0);
        /* Positions the config gives are honoured on this path too.  They
         * used to be silently ignored when no medium block was present
         * (--save-config exposed it: a node configured at (0,0) was saved
         * at the default circular layout's (20,0)).  Every config in the
         * tree that hits this path keeps all nodes within the default
         * range, so this changes no existing simulation output. */
        for (int i = 0; i < node_count; i++)
            if (config_loaded && i < config.node_count && config.nodes[i].has_position)
                radio_medium_set_position(&radio_medium, i,
                                          config.nodes[i].x, config.nodes[i].y);
        radio_medium_compute_neighbors(&radio_medium);
        /* Seed here too, so --seed (or a config seed without a "medium"
         * block) is never silently ignored on the default path.  With the
         * default 1.0 ratios the medium RNG is never consulted, so this
         * changes nothing observable for existing runs. */
        if (config.seed)
            radio_medium_set_seed(&radio_medium, (uint32_t)config.seed);
    }
    if (radio_medium.type == RADIO_MEDIUM_UDGM && !custom_medium) {
        printf("Radio medium: UDGM (tx_range=%.1f m, interference=%.1f m, "
               "tx_ratio=%.2f, rx_ratio=%.2f)\n",
               radio_medium.udgm.tx_range, radio_medium.udgm.interference_range,
               radio_medium.udgm.success_ratio_tx, radio_medium.udgm.success_ratio_rx);
        for (int i = 0; i < node_count; i++) {
            printf("  Node %d: pos=(%.1f, %.1f) neighbors=%d\n", nodes[i].id,
                   radio_medium.nodes[i].x, radio_medium.nodes[i].y,
                   radio_medium.neighbors[i].count);
        }
    }

    /* Initial-state setup: register native motes' radio slot 0 with the
     * appropriate spectrum (chip-emulated nodes do this through their
     * own driver init -> sim_host_t.radio_set_channel callback). After
     * this point, native channels are pulled inline at every byte/frame
     * delivery site by sync_native_node_channel(). */
    sync_node_channels();

    /* Initialize test engine if config has test section */
    static js_test_engine_t js_engine;  /* js_test_init clears it */
    bool use_js_engine = false;

    if (config_loaded && config.has_js_script) {
        /* Load JS script */
        char *js_script = NULL;
        if (config.js_script_inline) {
            js_script = config.js_script_inline;
        } else if (config.js_script_path[0]) {
            FILE *jf = fopen(config.js_script_path, "r");
            if (!jf) {
                fprintf(stderr, "Failed to open JS script: %s\n",
                        config.js_script_path);
                return SHELL_EXIT_INVALID;
            }
            fseek(jf, 0, SEEK_END);
            long jlen = ftell(jf);
            fseek(jf, 0, SEEK_SET);
            js_script = malloc((size_t)jlen + 1);
            size_t got = fread(js_script, 1, (size_t)jlen, jf);
            fclose(jf);
            if (got != (size_t)jlen) {
                fprintf(stderr, "Failed to read JS script: %s\n",
                        config.js_script_path);
                free(js_script);
                return SHELL_EXIT_INVALID;
            }
            js_script[jlen] = '\0';
        }
        if (js_script) {
            /* Collect node IDs */
            int js_node_ids[MAX_NODES];
            for (int i = 0; i < node_count; i++)
                js_node_ids[i] = nodes[i].id;

            if (js_test_init(&js_engine, js_script, js_node_ids, node_count) == 0) {
                use_js_engine = true;
                /* M36: the JS line feed is a service on_event now. */
                js_test_service_start(&js_test_svc, &js_engine);
                if (!js_svc_attached)
                    js_svc_attached = sim_service_attach(&sim_rt,
                        sim_registry_find_service(&g_registry, "js-test"),
                        &js_test_svc) >= 0;
                /* Use timeout from JS TIMEOUT() call if set, else from config.
                 * Add margin so the sim loop runs past the timeout point,
                 * allowing js_test_check_timeout to fire the callback.
                 * If no TIMEOUT but GENERATE_MSG is used, compute duration
                 * from the last scheduled message + margin. */
                if (js_engine.timeout_us > 0) {
                    total_ns = js_engine.timeout_us * 1000LL + 10 * MS_TO_NS;
                } else if (js_engine.gen_msg_count > 0) {
                    /* No TIMEOUT — use last GENERATE_MSG time + 60s margin */
                    int64_t last_gen = 0;
                    for (int g = 0; g < js_engine.gen_msg_count; g++)
                        if (js_engine.gen_msgs[g].at_us > last_gen)
                            last_gen = js_engine.gen_msgs[g].at_us;
                    total_ns = last_gen * 1000LL + 60000LL * MS_TO_NS;
                }
                printf("Test: JavaScript engine (timeout=%lld ms)\n",
                       (long long)(total_ns / MS_TO_NS));
                /* The GENERATE_MSG instants are pinned on the kernel
                 * queue once the clock is set, below. */
            } else {
                fprintf(stderr, "Failed to initialize JS test engine\n");
                return SHELL_EXIT_INVALID;
            }
            if (js_script != config.js_script_inline)
                free(js_script);
        }
        json_test_service_start(&json_test_svc, NULL);
    } else if (config_loaded && config.has_test) {
        /* already armed before the boot loop above */
        printf("Test: %d steps", config.test.step_count);
        if (config.test.fail_on_count > 0)
            printf(", %d fail_on patterns", config.test.fail_on_count);
        if (config.test.timeout_is_success)
            printf(", timeout_is_success");
        if (config.test.validator_count > 0)
            printf(", %d validators", config.test.validator_count);
        if (config.test.action_count > 0)
            printf(", %d actions", config.test.action_count);
        printf("\n");
    }

    /* Initialize timeline and node state tracking.
     * M32: the timeline is a service now — attach runs tl_init() and the
     * host's fan-out observer delivers the frame/LED/interference events to
     * it.  Attaching here (right after the test-engine observer, before the
     * serial services) keeps the fan-out order identical to the old direct
     * timeline subscription. */
    timeline_svc.node_id = mote_node_id;
    if (first_pass)   /* a restart re-initializes the timeline (tl_init) */
        sim_service_attach(&sim_rt,
                           sim_registry_find_service(&g_registry, "timeline"),
                           &timeline_svc);
    memset(node_states, 0, sizeof(node_states));
    memset(prev_node_states, 0, sizeof(prev_node_states));
    memset(obs_radio_state, 0, sizeof(obs_radio_state));
    memset(prev_last_tx_ns, 0, sizeof(prev_last_tx_ns));


    /* Set up serial socket server for border-router tests.  Once: across a
     * restart the listener, its client and the external command stay up
     * (the bridged node is the same configured node), where starting again
     * failed to bind the port the first listener still held. */
    if (first_pass && config_loaded && config.has_serial_socket) {
        /* Find the node index for the bridged node */
        for (int i = 0; i < node_count; i++) {
            if (nodes[i].id == config.serial_socket_node) {
                ss_node_idx = i;
                break;
            }
        }
        if (ss_node_idx < 0) {
            fprintf(stderr, "serial_socket: node %d not found\n",
                    config.serial_socket_node);
        } else {
            /* The bridge taps the bridged node's UART bytes off the
             * kernel observer stream (SIM_OBS_MOTE_UART_BYTE emitted in
             * mixed_uart_callback) — no per-node callback swap needed. */
            if (sim_serial_bridge_start(&serial_bridge, &sim_rt,
                                        ss_node_idx,
                                        config.serial_socket_port,
                                        ss_inject_into_node, NULL) < 0) {
                fprintf(stderr, "serial_socket: failed to create listener\n");
            } else {
                /* M31: register the bridge (and, if configured, the
                 * external-command child) with the service host so the
                 * loop polls them via sim_service_poll_all and tears them
                 * down in reverse at ss_cleanup. */
                sim_service_attach(&sim_rt,
                                   sim_registry_find_service(&g_registry,
                                                             "serial-bridge"),
                                   &serial_bridge);
                if (config.serial_socket_command[0]) {
                    /* COOJA.testlog tee + child launch live in the
                     * external-command service (milestone 8.2). */
                    sim_external_command_start(&external_cmd, &sim_rt,
                                               config.serial_socket_command);
                    sim_service_attach(&sim_rt,
                                       sim_registry_find_service(&g_registry,
                                                                 "external-command"),
                                       &external_cmd);
                }
            }
        }
    }

    /* Wall-clock pacing target.  0 = unpaced (the headless default: run as
     * fast as possible).  The live UI and the serial bridge default to 10x
     * as before; a config `speed`, --speed/--realtime, or the shell's
     * `speed` command override that.  The loop paces whenever the ratio is
     * non-zero (sim_control_pacing). */
    {
        double spd = 0.0;
        if (ui_service_active(&ui_svc) || sim_serial_bridge_active(&serial_bridge))
            spd = 10.0;
        if (config_loaded && config.speed > 0)
            spd = config.speed;
        if (cli_speed >= 0.0)
            spd = cli_speed;
        sim_control_set_speed(&sim_ctl, spd);
    }
    if (start_paused)
        sim_control_pause(&sim_ctl);

    /* Apply per-node startup delay to desynchronize timers.
     * Each node gets a random start_ns offset. Before its start time,
     * the node is not stepped and does not receive RF. */
    if (config.startup_delay_ms > 0) {
        unsigned int delay_seed = config.seed ? (unsigned int)config.seed : 12345;
        printf("Applying startup delay spread: 0-%d ms\n", config.startup_delay_ms);
        for (int i = 0; i < node_count; i++) {
            delay_seed = delay_seed * 1103515245 + 12345;
            int delay_ms = (int)(delay_seed % (unsigned int)config.startup_delay_ms);
            int64_t delay_ns = (int64_t)delay_ms * MS_TO_NS;

            /* M54: each kind applies its own startup-delay shift via the
             * vtable op (ARM shifts cpu sim_time+cycles; native shifts its
             * pending etimer/rtimer deadlines; MSP430/JS have no op).  The
             * op reports whether it advanced the mote's local sim-time. */
            sim_mote_t *m = &mote_store[i];
            bool advanced = m->ops->apply_startup_delay
                            ? m->ops->apply_startup_delay(m, delay_ns)
                            : false;
            /* For all node types: set start_ns so the node isn't stepped
             * until its delay has elapsed.  When the op already advanced
             * sim_time (ARM), node_sim_time_ns(i) already reflects the
             * post-delay timestamp, so use it directly; adding delay_ns
             * again would double-count it (Node 1 reported "start at 109 ms"
             * for a 54 ms delay because of this). */
            int64_t base_ns = node_sim_time_ns(i);
            node_start_ns[i] = advanced ? base_ns : base_ns + delay_ns;
            printf("  Node %d: start at %lld ms (delay %d ms)\n",
                   nodes[i].id,
                   (long long)(node_start_ns[i] / MS_TO_NS), delay_ms);
        }
    }

    /* Track action execution index */
    int action_idx = 0;

    printf("\n--- Simulation running ---\n\n");

    /* Debug: PC trace for cc2420_transmit + TSCH EB on all MSP430 nodes (M55:
     * the install + counters live in the MSP430 module; the call is type-blind
     * — non-MSP430 nodes return 0).  Opt-in via CSIM_PC_TRACE=1. */
    if (pc_trace_on()) {
        for (int i = 0; i < node_count; i++) {
            uint32_t eb = 0, qa = 0;
            uint32_t tx_addr = msp430_elf_mote_install_pc_trace(&nodes[i], &eb, &qa);
            if (tx_addr)
                printf("  PC trace: cc2420_transmit=0x%04x eb_process=0x%04x queue_add=0x%04x (Node %d)\n",
                       tx_addr, eb, qa, nodes[i].id);
        }
    }

    /* Start sim_time_ns at max of all nodes' current sim_time_ns */
    int64_t sim_ns = 0;
    for (int i = 0; i < node_count; i++) {
        int64_t t = node_sim_time_ns(i);
        if (t > sim_ns) sim_ns = t;
    }
    printf("  Initial sim_time: %lld ns (%lld ms)\n",
           (long long)sim_ns, (long long)(sim_ns / MS_TO_NS));

    int64_t sim_start_ns = sim_ns;   /* pacing baseline; end_ns may be unlimited */
    int64_t end_ns = sim_ns + total_ns;
    int64_t progress_end_ns = end_ns;
    if (shell_enabled) {
        /* Interactive: no duration limit — the run ends at `exit`.  An
         * explicit -t pauses the run at that time instead of ending it (the
         * user keeps the prompt; `run` continues); a config timeout_ms is
         * ignored, with a note, because a prompt that goes dead after the
         * config's test duration is a surprise.  With --paused the user's
         * first `run` already decides, so no auto-pause is armed. */
        if (sim_ms_set && !start_paused) {
            /* The horizon itself is armed once the kernel clock is set
             * (below), so that it counts from the session's start. */
            if (shell_svc.stdin_tty || ui_enabled)
                printf("  --shell: -t %d ms pauses the simulation at that time (run to continue)\n", sim_ms);
            else
                printf("  --shell: -t %d ms ends the run at that time (no terminal to type `run` at)\n", sim_ms);
        } else if (!sim_ms_set && config_loaded && config.timeout_ms > 0) {
            printf("  --shell: the config's timeout_ms (%d) is ignored; the run ends at `exit`\n",
                   config.timeout_ms);
        }
        end_ns = INT64_MAX;
    }
    g_save_timeout_ms = sim_ms;
    g_save_elapsed = shell_enabled || script_path;
    g_sim_start_ns = sim_start_ns;

    /* --ui-record: the run's end is settled now (see where the recording
     * begins, before the motes boot). */
    ui_service_record_set_end(&ui_svc, end_ns);
    /* M34: the per-tick progress report is a service now.  Cadence state +
     * the print move into progress_service; the explicit tick stays at the
     * original loop position so the line interleaves with mote UART output
     * byte-for-byte as before. */
    progress_service_start(&progress_svc, sim_ns, total_ns, progress_end_ns,
                           &node_count, progress_describe_node);
    if (first_pass)
        sim_service_attach(&sim_rt,
                           sim_registry_find_service(&g_registry, "progress"),
                           &progress_svc);

    /* Renode co-simulation.  Attached after every node exists, because the
     * service has to find the device node before it can answer a bus access.
     * A failure here is fatal rather than a warning: a run that quietly
     * free-runs without the master that was meant to drive it would look
     * like a pass. */
    if (renode_requested && first_pass) {
        /* Applied here, not at parse time: --renode resets the config to its
         * defaults, so a --renode-freq that came first would be lost. */
        if (renode_freq_override)
            renode_svc.cfg.freq_hz = renode_freq_override;
        if (sim_service_attach(&sim_rt,
                               sim_registry_find_service(&g_registry, "renode"),
                               &renode_svc) < 0) {
            fprintf(stderr, "renode: co-simulation could not start\n");
            ui_service_destroy(&ui_svc);   /* closes a --ui-record document */
            return SHELL_EXIT_INVALID;
        }
    }

    /* M65/M66: load plugins from --plugin (CLI) and config v2 plugins[] (after
     * the built-in services, so plugins observe last).  Register-then-attach:
     * record the catalog size, load each plugin (which registers its services),
     * then attach the newly-registered services.  When no plugin is given this
     * whole block is a no-op, so the default path stays byte-identical.
     * First pass only: a restart keeps them (their on_restart is called). */
    if (first_pass) {
        int svc_before = g_registry.service_count;
        /* A plugin that cannot be loaded or attached ends the run before it
         * starts: a misspelt name would otherwise run without the output it
         * was asked for and still pass. */
        int plugin_failed = 0, arc;
        /* CLI --plugin paths (always .so paths). */
        for (int p = 0; p < plugin_path_count; p++) {
            char err[256] = {0};
            if (sim_plugin_load(plugin_paths[p], &g_registry, err, sizeof(err)) < 0) {
                fprintf(stderr, "plugin: %s: %s\n", plugin_paths[p], err);
                plugin_failed = 1;
            }
        }
        /* Config v2 plugins[]: a "/"-bearing or ".so"-suffixed entry is a path
         * to dlopen; otherwise it names a COMPILED-IN service ("builtin:NAME"
         * or bare "NAME") that the static registry already holds — attach it by
         * name (Cooja's built-in-plugin style).  `attached_builtin` records
         * whether any was attached so radio-state tracking turns on for them
         * too. */
        bool attached_builtin = false;
        for (int p = 0; config_loaded && p < config.plugin_count; p++) {
            const char *entry = config.plugins[p];
            if (!entry[0]) continue;  /* truncated entry (parser blanked it) */
            size_t len = strlen(entry);
            int is_path = strchr(entry, '/') != NULL ||
                          (len > 3 && strcmp(entry + len - 3, ".so") == 0);
            if (is_path) {
                char err[256] = {0};
                if (sim_plugin_load(entry, &g_registry, err, sizeof(err)) < 0) {
                    fprintf(stderr, "plugin: %s: %s\n", entry, err);
                    plugin_failed = 1;
                }
            } else {
                const char *name = strncmp(entry, "builtin:", 8) == 0
                                       ? entry + 8 : entry;
                const sim_service_ops_t *ops =
                    sim_registry_find_service(&g_registry, name);
                if (!ops) {
                    fprintf(stderr, "plugin: unknown builtin service '%s'\n",
                            name);
                    plugin_failed = 1;
                } else if ((arc = sim_service_attach(&sim_rt, ops,
                               /* energest reads the config's energest:
                                * section; the others take no config */
                               strcmp(name, "energest") == 0 ? (const void *)&config
                                                             : NULL)) < 0) {
                    /* A refusal (SIM_SERVICE_REFUSED) has said why. */
                    if (arc != SIM_SERVICE_REFUSED)
                        fprintf(stderr, "plugin: failed to attach builtin '%s' "
                                "(needs config it wasn't given?)\n", name);
                    plugin_failed = 1;
                } else {
                    attached_builtin = true;
                }
            }
        }
        /* Attach the dynamically-registered (.so) services — those appended to
         * the catalog during this block.  Built-ins were attached by name above
         * (they're already in the catalog, so this range excludes them). */
        for (int s = svc_before; s < g_registry.service_count; s++) {
            const sim_service_ops_t *ops = g_registry.services[s];
            if (sim_service_attach(&sim_rt, ops, NULL) < 0) {
                fprintf(stderr, "plugin: failed to attach service '%s'\n",
                        ops && ops->name ? ops->name : "?");
                plugin_failed = 1;
            }
        }
        if (plugin_failed) {
            /* A plugin that does not load is a configuration error, not a
             * run without it: the result would be of another experiment. */
            ui_service_destroy(&ui_svc);
            return run_invalid("plugin: a plugin or built-in service did not load (see above)");
        }
        /* A plugin service may want the radio-state stream (e.g. an energy /
         * duty-cycle tracker): it is turned on when any plugin service was
         * attached (dynamic .so OR a named built-in), so SIM_OBS_RADIO_STATE
         * flows headless.  Frames (SIM_OBS_PACKET_FRAME with their bytes)
         * flow headless only for a service that asks (wants_frames: an
         * overlay reading roles from the packets), since capturing and
         * analysing every frame costs time.  No plugin → flags stay off →
         * byte-identical. */
        if (g_registry.service_count > svc_before || attached_builtin)
            sim_runtime_set_radio_state_tracking(&sim_rt, true);
        if (sim_service_any_wants_frames(&sim_rt))
            sim_runtime_set_frame_events(&sim_rt, true);
        /* Overlay descriptors (config v2 `overlays:`): one service draws
         * them all.  One that does not load stops the run here. */
        if (config.overlay_count > 0) {
            extern const sim_service_ops_t descriptor_overlay_service_ops;
            if (sim_service_attach(&sim_rt, &descriptor_overlay_service_ops, &config) < 0) {
                ui_service_destroy(&ui_svc);
                return SHELL_EXIT_INVALID;
            }
            sim_runtime_set_radio_state_tracking(&sim_rt, true);
        }
    }
    first_pass = false;
    /* Power-state tracking (energest) starts with the run: every node's
     * lanes as its boot left them.  On every pass — a restart boots the
     * nodes again. */
    for (int i = 0; i < node_count; i++) power_resync_node(i);

    /* M72: a config naming a non-built-in medium (custom_medium, computed
     * above) is resolved here — after plugins load — by looking the name up in
     * the registry and re-binding the medium to that policy.  The built-in
     * path never enters this branch, so it stays byte-identical. */
    if (custom_medium) {
        const sim_medium_type_t *mt =
            sim_registry_find_radio_medium(&g_registry, config.medium_name);
        if (!mt) {
            /* No silent fallback: a run on another medium than the one asked
             * for answers a question nobody put. */
            ui_service_destroy(&ui_svc);
            return run_invalid("medium: unknown type '%s'", config.medium_name);
        } else {
            /* Run the named medium on the UDGM pipeline with its own policy.
             * configure_udgm sets type+params (+ the built-in ops), then we
             * override ops; positions + neighbors follow. */
            radio_medium_configure_udgm(&radio_medium,
                config.tx_range, config.interference_range,
                config.success_ratio_tx, config.success_ratio_rx);
            radio_medium.type = mt->pipeline;
            radio_medium.ops  = mt->ops;
            for (int i = 0; i < node_count; i++)
                if (i < config.node_count && config.nodes[i].has_position)
                    radio_medium_set_position(&radio_medium, i,
                        config.nodes[i].x, config.nodes[i].y);
            radio_medium_compute_neighbors(&radio_medium);
            if (config.seed)
                radio_medium_set_seed(&radio_medium, (uint32_t)config.seed);
            printf("Radio medium: %s (plugin)\n", mt->name);
        }
    }

    int64_t ui_interval_ns = 100LL * MS_TO_NS;  /* 100ms sim time between UI updates */
    int64_t next_ui_ns = sim_ns + ui_interval_ns;

    /* Initialize event queue for Cooja-model sequential stepping. */
    sim_eq_init(&sim_eq);
    for (int i = 0; i < node_count; i++) {
        if (node_start_ns[i] >= INT64_MAX) continue;  /* removed node */
        sim_schedule_mote_wakeup(&sim_rt, i, node_start_ns[i]);
    }



    /* Phase timing (ms), opt-in via CSIM_PHASE_TIMING=1.
     *
     * Off by default because the two clock reads it needs per event-pump
     * iteration cost real time: `mach_absolute_time` was 7.0% of self time
     * in an ARM interpreter profile, second only to arm_step itself
     * (docs/design/arm-performance-plan.md §0.1).
     *
     * The four other phases this block used to report — distribute, deliver,
     * flush/output, channel sync — were written zero times anywhere in the
     * runner and always printed 0.0 ms; they are gone (refactor-plan.md §8
     * D5).  What remains is the one live number: how much wall time is spent
     * inside the CPU step versus the kernel/event-pump around it, which is
     * what tells you whether an ARM workload is interpreter-bound. */
    double time_step = 0;

    /* The kernel clock starts at the first scheduled wakeup, not at the
     * latest boot time: the initial wakeups sit at node_start_ns (0 without
     * a startup delay), and a first slice starting at boot time would show
     * services and commands a time the pump then steps back from.  Set
     * now_ns too, so a --paused shell sees the same time the pump will. */
    if (!sim_rt.clock_source) {
        int64_t first_ev = sim_eq_peek_time(&sim_eq);
        if (first_ev < sim_ns) sim_ns = first_ev;
    }
    sim_rt.now_ns = sim_ns;
    /* A shell session starts here, at that time: its elapsed time (the
     * report, --save-config) and the -t horizon count from it, so `run
     * 100ms` reports 100 ms and `-t 100` pauses when `status` reads
     * 0.100 s.  Headless runs keep end_ns from the boot time, unchanged. */
    if (shell_enabled) {
        sim_start_ns = sim_ns;
        g_sim_start_ns = sim_ns;
        if (sim_ms_set && !start_paused)
            sim_control_set_horizon(&sim_ctl, sim_ns + total_ns);
    }
    /* Milestone 8.3b: pin each GENERATE_MSG firing time on the kernel
     * queue so the loop's time advance lands exactly on it — scripted
     * serial input is injected at the scripted instant, not the next
     * iteration boundary.  Here, after sim_eq_init and with the clock
     * set: pinned earlier the pins were wiped with the queue, and an
     * instant before the first wakeup would have moved the start. */
    if (use_js_engine) {
        for (int g = 0; g < js_engine.gen_msg_count; g++) {
            int64_t t = js_engine.gen_msgs[g].at_us * 1000LL;
            sim_schedule_test_action(&sim_rt, t > sim_ns ? t : sim_ns);
        }
    }

    double t_start = get_time_ms();
    csim_cli_paused_ms = 0.0;
    if (wall_timeout_ms > 0)
        shell_svc.wall_deadline_ms = t_start + wall_timeout_ms;
    pump_wall_deadline_ms = wall_timeout_ms > 0 ? t_start + wall_timeout_ms : 0;
    sim_runtime_set_interrupt_poll(&sim_rt, pump_interrupt, NULL);
    /* Pacing baseline, separate from t_start (the end-of-run wall time):
     * rebased on every speed change / resume and continuously while paused. */
    double  pace_t0 = t_start;
    int64_t pace_base_ns = sim_ns;
    uint32_t pace_epoch = sim_ctl.speed_epoch;

    /* Wall-clock bound (--wall-timeout): the one thing that turns a hang
     * — a firmware that never prints, a session waiting on input that
     * never comes — into a clean exit instead of a stuck process.  It
     * never influences the simulation: it only ends the run. */
    bool wall_timeout_hit = false;
    bool ui_test_verdict_noted = false;   /* --ui: the verdict, said once */

    /* --run-dir: record what is about to run.  Once per process — a UI
     * restart re-enters here, and the evidence is of the run as started. */
    if (g_run_dir.active && !g_run_dir.replay_config) {
        if (run_dir_write_effective_config(sim_ms) != 0)
            return 4;   /* simulator_error */
        g_run_dir.seed = config.seed;
        g_run_dir.nodes = node_count;
        for (int i = 0; i < node_count; i++) {
            const char *type = (config_loaded && i < config.node_count)
                               ? config.nodes[i].type_name : "";
            run_dir_add_firmware(&g_run_dir, nodes[i].firmware_path, type,
                                 nodes[i].id);
            if (nodes[i].secure_firmware_path[0])
                run_dir_add_firmware(&g_run_dir, nodes[i].secure_firmware_path,
                                     type, nodes[i].id);
        }
        /* Wall-clock inputs make a run unrepeatable from its seed alone. */
        g_run_dir.nondeterministic =
            ui_enabled || shell_enabled || sim_control_pacing(&sim_ctl) ||
            sim_rt.clock_source != NULL ||
            (config_loaded && config.has_serial_socket);
        sim_ctl.on_action = run_dir_on_action;
    }

    int ss_has_command = sim_external_command_launched(&external_cmd);
    int64_t clock_quantum_end = INT64_MIN;   /* end of the master's current quantum */
    while (sim_ns < end_ns || ui_service_active(&ui_svc) ||
           (sim_serial_bridge_active(&serial_bridge) && ss_has_command) ||
           sim_rt.clock_source) {
        /* Check for restart request from UI */
        if (ui_service_restart_requested(&ui_svc) || g_restart_requested) break;
        if (wall_timeout_ms > 0 && !wall_timeout_hit &&
            get_time_ms() - t_start >= wall_timeout_ms) {
            wall_timeout_hit = true;
            printf("\n--wall-timeout: %.3f s of wall-clock time reached at "
                   "%.3f s simulated: ending the run\n",
                   wall_timeout_ms / 1000.0,
                   (double)sim_runtime_now_ns(&sim_rt) / 1e9);
            fflush(stdout);
            sim_runtime_request_stop(&sim_rt);
            break;
        }
        /* A stop requested while paused (shell `exit`) must not run one
         * more slice. */
        if (csim_cli_stop) sim_runtime_request_stop(&sim_rt);
        if (sim_runtime_stop_requested(&sim_rt)) break;
        if (sim_ctl.speed_epoch != pace_epoch) {
            pace_epoch = sim_ctl.speed_epoch;
            pace_t0 = get_time_ms();
            pace_base_ns = sim_ns;
        }

        if (csim_cli_pause_at_end && !cli_end_paused && sim_ns >= end_ns &&
            ui_service_active(&ui_svc) && !sim_control_paused(&sim_ctl)) {
            cli_end_paused = true;
            sim_control_pause(&sim_ctl);
            printf("Paused at the end of the simulated duration (%.3f s): "
                   "Play runs on, Ctrl-C quits\n", (double)sim_ns / 1e9);
            fflush(stdout);
        }

        /* When paused, poll the WebSocket / shell input and sleep, but skip
         * to the UI broadcast (no event is dispatched — §3.12). */
        if (sim_control_paused(&sim_ctl)) {
            if (csim_cli_enter_resumes && !shell_service_active(&shell_svc)) {
                struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
                char line[256];
                if (poll(&pfd, 1, 0) > 0 &&
                    fgets(line, sizeof(line), stdin) != NULL) {
                    csim_cli_enter_resumes = 0;
                    sim_control_resume(&sim_ctl);
                    continue;
                }
            }
            double paused_t0 = get_time_ms();
            if (ui_service_active(&ui_svc)) ui_service_poll(&ui_svc);
            if (shell_service_active(&shell_svc))
                shell_service_pump_paused(&shell_svc, 50);   /* reads + runs commands */
            else
                usleep(50000); /* 50ms */
            csim_cli_paused_ms += get_time_ms() - paused_t0;
            /* Keep the pacing baseline at "now" so resuming doesn't cause a
             * burst (and t_start still measures the whole run). */
            pace_t0 = get_time_ms();
            pace_base_ns = sim_ns;
            goto ui_broadcast;
        }

        /* Advance simulation time: jump to next event in queue, capped for UI.
         *
         * With an external clock source installed the horizon is not ours to
         * pick: whoever owns the clock decides it, and we run to exactly that
         * time so the two clocks stay together.  Deliberately NOT capped to
         * the next event — stopping early would report the master's quantum
         * as finished when it was not.  See sim_clock_source_t. */
        if (sim_rt.clock_source) {
            /* Ask the master for a new quantum only once the previous one
             * has been fully run; the reply for it goes out on that call. */
            if (clock_quantum_end <= sim_ns) {
                int64_t h = sim_rt.clock_source->next_horizon(
                    sim_rt.clock_source->state, sim_ns);
                if (h < 0) break;      /* master gone, or asked us to stop */
                clock_quantum_end = h;
            }
            /* Script actions are applied below at the loop's current time,
             * BEFORE the pump runs the interval that ends there.  The normal
             * path below lands on an action's time, and its slice already
             * ends at the next event, so nothing is due between the two.  A
             * master's quantum ignores the queue: with a 10 s quantum a
             * `remove` at 5 s would be applied before the node had run at
             * all.  So sub-step the quantum at an upcoming action in two
             * moves -- stop one ns short of it, so the pump reaches it, then
             * land on it, so the action applies. */
            int64_t sub = clock_quantum_end;
            if (config_loaded && config.has_test &&
                action_idx < config.test.action_count) {
                int64_t at = config.test.actions[action_idx].at_ms * MS_TO_NS;
                if (at > sim_ns && at <= sub)
                    sub = (at - 1 > sim_ns) ? at - 1 : at;
            }
            sim_ns = sub;
        } else {
            int64_t next_event = sim_eq_peek_time(&sim_eq);
            int64_t max_ns = ui_service_active(&ui_svc) ? sim_ns + 100LL * MS_TO_NS
                : (sim_serial_bridge_active(&serial_bridge) ||
                   sim_control_pacing(&sim_ctl)) ? sim_ns + TIME_STEP_NS
                : end_ns;
            /* Shell: bound a slice so stdin is polled at least every
             * simulated second (10 ms when pacing) even when the event queue
             * is sparse. */
            if (shell_service_interactive(&shell_svc)) {
                int64_t cap = sim_ns + (sim_control_pacing(&sim_ctl) ? 10 : 1000) * MS_TO_NS;
                if (cap < max_ns) max_ns = cap;
            }
            /* `run <duration>` / `step <duration>`: never overshoot the
             * auto-pause horizon. */
            max_ns = sim_control_slice_cap(&sim_ctl, max_ns);
            if (next_event < max_ns) max_ns = next_event;
            /* Land on the next timed action.  Config actions are not pinned
             * in the event queue, and node ticks are not always ms-dense: a
             * tickless OS idle with no timer armed (RIOT) has no event for
             * seconds, and the action was applied at whatever event came
             * next.  max_ns is already capped at the next event, so nothing
             * is due before the action: no need for the quantum path's
             * stop one ns short. */
            if (config_loaded && config.has_test &&
                action_idx < config.test.action_count) {
                int64_t at = config.test.actions[action_idx].at_ms * MS_TO_NS;
                if (at > sim_ns && at < max_ns)
                    max_ns = at;
            }
            /* Land on the script's TIMEOUT too, as Cooja does (its timeout
             * is an event of its own).  The check below runs once per step,
             * and steps go from event to event: with no mote event at the
             * TIMEOUT instant, the callback ran at the next one -- for a
             * 10-node RPL network at the end of the 10 ms margin, so every
             * 60 s test ended at 60.010 s. */
            if (use_js_engine && js_engine.finished == 0 &&
                js_engine.timeout_us > 0) {
                int64_t at = js_engine.timeout_us * 1000LL;
                if (at > sim_ns && at < max_ns)
                    max_ns = at;
            }
            if (next_event <= sim_ns) {
                /* Events are still due at the current instant — a pause or a
                 * `step` budget stopped the pump mid-slice.  Finish them
                 * before moving on, so now_ns never steps back. */
                max_ns = sim_ns;
            } else if (max_ns <= sim_ns) {
                max_ns = sim_ns + 1000;  /* min 1µs advance */
            }
            sim_ns = max_ns;
        }
        sim_rt.now_ns = sim_ns;

        /* Cooja model: each node schedules its own next wakeup via sim_eq.
         * No explicit "step all nodes" — the event queue ensures all active
         * nodes get regular ticks through schedule_emulated_wakeup(). */

        /* Execute timed actions */
        if (config_loaded && config.has_test) {
            while (action_idx < config.test.action_count &&
                   sim_ns >= config.test.actions[action_idx].at_ms * MS_TO_NS) {
                const sim_test_action_t *act = &config.test.actions[action_idx];
                /* The bodies live in sim_control (shared with the JS
                 * executor, the UI and the shell); the log lines stay here
                 * so the output is unchanged.  No WAKE flag: the JSON path
                 * never woke the node after a reboot, and a send wakes its
                 * node itself (the mote's serial input schedules it). */
                if (act->type == TEST_ACTION_MOVE) {
                    if (sim_control_move(&sim_ctl, act->node, act->x, act->y) == 0 &&
                        verbose)
                        printf("  ACTION: move node %d to (%.1f, %.1f) at %lld ms\n",
                               act->node, act->x, act->y,
                               (long long)(sim_ns / MS_TO_NS));
                } else if (act->type == TEST_ACTION_SEND) {
                    /* M14: one platform-dispatched path; natives get the
                     * Cooja append + immediate-wakeup contract. */
                    if (sim_control_send(&sim_ctl, act->node,
                                         (const uint8_t *)act->data,
                                         (int)strlen(act->data), 0) >= 0 &&
                        verbose)
                        printf("  ACTION: send to node %d \"%s\" at %lld ms\n",
                               act->node, act->data,
                               (long long)(sim_ns / MS_TO_NS));
                } else if (act->type == TEST_ACTION_SEND_ALL) {
                    sim_control_send_all(&sim_ctl, (const uint8_t *)act->data,
                                         (int)strlen(act->data), 0);
                    if (verbose)
                        printf("  ACTION: send_all \"%s\" at %lld ms\n",
                               act->data, (long long)(sim_ns / MS_TO_NS));
                } else if (act->type == TEST_ACTION_REMOVE) {
                    if (sim_control_remove(&sim_ctl, act->node) == 0 && verbose)
                        printf("  ACTION: remove node %d at %lld ms\n",
                               act->node, (long long)(sim_ns / MS_TO_NS));
                } else if (act->type == TEST_ACTION_ADD) {
                    /* Reboot node: destroy, reinitialize, set time to now */
                    if (sim_control_index_of_id(&sim_ctl, act->node) >= 0) {
                        if (verbose)
                            printf("  ACTION: add (reboot) node %d at %lld ms\n",
                                   act->node, (long long)(sim_ns / MS_TO_NS));
                        sim_control_reboot(&sim_ctl, act->node, 0);
                    }
                }
                action_idx++;
            }
        }

        /* JS engine: check GENERATE_MSG events and drain pending actions */
        if (use_js_engine) {
            js_test_check_gen_msgs(&js_engine, sim_ns / 1000);
            sim_test_action_t js_actions[16];
            int js_act_count = js_test_drain_actions(&js_engine, js_actions, 16);
            for (int ja = 0; ja < js_act_count; ja++) {
                const sim_test_action_t *act = &js_actions[ja];
                /* Same sim_control bodies as the JSON executor; the JS
                 * path's one historical difference — it wakes a rebooted
                 * node at once — is the WAKE flag on reboot. */
                if (act->type == TEST_ACTION_SEND) {
                    /* M14: same platform-dispatched injection as the JSON
                     * action path.  Natives now use the Cooja append +
                     * immediate-wakeup contract instead of overwrite +
                     * synchronous step — the wakeup fires in the next pump
                     * at the mote's own sim time. */
                    uint8_t line[sizeof act->data + 1];
                    int idx = sim_control_index_of_id(&sim_ctl, act->node);
                    int len = js_write_line(idx, act->data, line);
                    if (sim_control_send(&sim_ctl, act->node, line, len, 0) >= 0 &&
                        verbose)
                        printf("  JS ACTION: send node %d \"%s\"\n",
                               act->node, act->data);
                } else if (act->type == TEST_ACTION_SEND_ALL) {
                    /* Per node: the line end depends on the mote kind. */
                    for (int i = 0; i < num_nodes; i++) {
                        if (!sim_control_node_active(&sim_ctl, i)) continue;
                        uint8_t line[sizeof act->data + 1];
                        int len = js_write_line(i, act->data, line);
                        sim_control_send(&sim_ctl, nodes[i].id, line, len, 0);
                    }
                    if (verbose)
                        printf("  JS ACTION: send_all \"%s\"\n", act->data);
                } else if (act->type == TEST_ACTION_REMOVE) {
                    if (sim_control_remove(&sim_ctl, act->node) == 0 && verbose)
                        printf("  JS ACTION: remove node %d\n", act->node);
                } else if (act->type == TEST_ACTION_ADD) {
                    if (verbose)
                        printf("  JS ACTION: add node %d (type=%d, types=%d)\n",
                               act->node, act->mote_type, config.mote_type_count);
                    int found = sim_control_index_of_id(&sim_ctl, act->node);
                    if (found < 0) {
                        /* Dynamic node creation using mote_types from config */
                        int type_idx = act->mote_type;
                        const char *fw = NULL, *sfw = NULL;
                        if (type_idx >= 0 && type_idx < config.mote_type_count &&
                            config.mote_type_firmware[type_idx][0]) {
                            fw = config.mote_type_firmware[type_idx];
                            sfw = config.mote_type_secure_firmware[type_idx];
                        }
                        if (fw) {
                            found = sim_control_add_typed(&sim_ctl,
                                                          config.mote_types[type_idx].name,
                                                          fw, sfw, act->node,
                                                          act->x, act->y, 0);
                            if (found >= 0 && verbose)
                                printf("  JS ACTION: create new node %d (type %d, fw=%s)\n",
                                       act->node, type_idx, fw);
                        }
                    }
                    if (found >= 0) {
                        if (verbose)
                            printf("  JS ACTION: add (reboot) node %d\n", act->node);
                        /* Reboot + re-seed clock + open the start gate, and
                         * schedule the node so it gets ticked immediately. */
                        sim_control_reboot(&sim_ctl, act->node, SIM_CONTROL_WAKE);
                    }
                } else if (act->type == TEST_ACTION_MOVE) {
                    if (sim_control_move(&sim_ctl, act->node, act->x, act->y) == 0 &&
                        verbose)
                        printf("  JS ACTION: move node %d to (%.1f, %.1f)\n",
                               act->node, act->x, act->y);
                }
            }

            /* Check JS timeout and test completion */
            int js_verdict = js_engine.finished != 0
                ? js_engine.finished
                : js_test_check_timeout(&js_engine, sim_ns / 1000);
            if (js_verdict != 0 &&
                verdict_ends_run(ui_service_active(&ui_svc), js_verdict,
                                 &ui_test_verdict_noted, sim_ns))
                break;
        }

        /* Service host tick (M31: serial bridge + external-command child).
         * poll_all walks attached services in order; the polls are
         * self-guarding no-ops when inactive. */
        if (sim_serial_bridge_active(&serial_bridge) ||
            sim_external_command_running(&external_cmd) ||
            shell_service_active(&shell_svc)) {
            sim_service_poll_all(&sim_rt);
            if (sim_external_command_exited(&external_cmd))
                break;
        }
        /* A service (the shell) may have paused or stopped the run from its
         * poll: skip the pump — the paused branch at the loop top waits. */
        if (sim_runtime_stop_requested(&sim_rt)) break;
        if (sim_control_paused(&sim_ctl)) goto ui_broadcast;

        /* Native channels are now sampled inline at every byte/frame
         * delivery site (sync_native_node_channel), so the periodic lazy
         * sync at tick boundaries is no longer needed. The dirty flag is
         * still cleared so the bookkeeping stays consistent for any
         * future readers. */
        if (channels_dirty)
            channels_dirty = false;

        {
            /* === SEQUENTIAL EVENT-DRIVEN PATH (COOJA model) ===
             * Pop events from the event queue, tick one node per event.
             * After each tick, check for TX and schedule receivers at
             * the same time (requestImmediateWakeup). Schedule the
             * ticked node's next wakeup based on timer state. */

            /* Clock reads only when phase timing is enabled — they are hot
             * enough to show up in a profile (see the accumulator above). */
            double t_phase = phase_timing_on() ? get_time_ms() : 0.0;

            /* Kernel event pump (milestone 10): pops events with
             * time <= sim_ns in (time, seq) order, advances now_ns to
             * each event's exact time (Cooja getSimulationTime()
             * semantics), drops stale-generation events, and dispatches
             * through mixed_dispatch_event.  It returns early, and stops
             * the run, when time stops at one instant (the same-instant
             * guard), and returns early for --wall-timeout / Ctrl-C. */
            sim_runtime_run_until(&sim_rt, sim_ns, mixed_dispatch_event,
                                  NULL);
            if (sim_runtime_stop_requested(&sim_rt))
                break;
            /* run-for horizon / step budget reached → PAUSED. */
            if (sim_control_after_pump(&sim_ctl))
                shell_service_on_autopause(&shell_svc);

            if (phase_timing_on())
                time_step += get_time_ms() - t_phase;
        }

        /* One-shot console injection for headless shell-driven tests:
         * feed CSIM_NODE0_INPUT to node 0 once the shell is up (after a short
         * settle).  `\n`/`\r` escapes become newlines.  Used to e.g. make one
         * RIOT node the RPL root over its UART shell. */
        {
            static int s_inj_done[16] = {0};
            int64_t now = sim_runtime_now_ns(&sim_rt);
            for (int ni = 0; ni < num_nodes && ni < 16; ni++) {
                if (s_inj_done[ni]) continue;
                char ev[28];  snprintf(ev, sizeof ev, "CSIM_NODE%d_INPUT", ni);
                const char *in = getenv(ev);
                if (!in) { s_inj_done[ni] = 1; continue; }
                char atk[28]; snprintf(atk, sizeof atk, "CSIM_NODE%d_AT_MS", ni);
                const char *atv = getenv(atk);
                int64_t at_ns = atv ? (int64_t)atol(atv) * 1000000LL : 500000000LL;
                if (now < at_ns) continue;
                uint8_t cmd[512]; int n = 0;
                for (const char *p = in; *p && n < (int)sizeof(cmd); p++) {
                    if (p[0] == '\\' && p[1] == 'n')      { cmd[n++] = '\n'; p++; }
                    else if (p[0] == '\\' && p[1] == 'r') { cmd[n++] = '\r'; p++; }
                    else cmd[n++] = (uint8_t)*p;
                }
                inject_serial(ni, cmd, n);
                /* Wake the node with a full slice's room so its CPU runs past
                 * idle WFI (wake → cpsie i → take the UART RX IRQ); the rest of
                 * the bytes drain in-slice via ENDRX-ack. */
                sim_schedule_mote_wakeup_if_earlier(&sim_rt, ni, now + 1000000LL);
                s_inj_done[ni] = 1;
            }
        }

        /* Update per-node radio/LED state for timeline (M16: the ops'
         * NULL-ness encodes which mote kinds are polled — CC2538 pushes
         * radio state via async callback, natives/JS have neither). */
        if (ui_service_observing(&ui_svc) ||
            sim_runtime_radio_state_tracking(&sim_rt)) {
            for (int i = 0; i < node_count; i++) {
                if (!node_active(i)) continue;
                update_radio_state(i);
                update_led_state(i);
            }
        }

        /* Test engine: check per-step timeout (M35: json_test service) */
        json_test_check_step_timeout(&json_test_svc, sim_ns, sim_ms);
        int json_verdict = json_test_finished(&json_test_svc);
        /* Steps passed but a validator short of its count: the report
         * will say failed, so the --ui note must too. */
        if (json_verdict > 0 && !json_test_validators_met(&json_test_svc))
            json_verdict = -1;
        if (json_verdict != 0 &&
            verdict_ends_run(ui_service_active(&ui_svc), json_verdict,
                             &ui_test_verdict_noted, sim_ns))
            break;

        /* WebSocket UI: poll and broadcast state (M39: serialization in the
         * websocket_ui service; the runner keeps the broadcast cadence +
         * wall-clock pacing because t_start is shared with serial mode and
         * the end-of-run perf print). */
        ui_broadcast:
        if (ui_service_observing(&ui_svc)) {
            if (!sim_control_paused(&sim_ctl)) ui_service_poll(&ui_svc);
            if (sim_ns >= next_ui_ns || sim_control_paused(&sim_ctl)) {
                if (!sim_control_paused(&sim_ctl)) next_ui_ns = sim_ns + ui_interval_ns;

                ui_service_set_stats(&ui_svc, rf_byte_count, uart_byte_count,
                                     (int)radio_medium.next_frame_id + stat_rf_frames,
                                     radio_bus.stats.frame_collided);
                ui_service_broadcast(&ui_svc, sim_ns);

                /* Real-time pacing: throttle to target speed for UI.
                 * Sleep in small increments (50ms max) so the socket poll
                 * can process incoming speed changes promptly. */
                double sim_elapsed_ms = (double)(sim_ns - pace_base_ns) / 1e6;
                for (;sim_control_pacing(&sim_ctl);) {
                    double wall_elapsed = get_time_ms() - pace_t0;
                    double target_wall = sim_elapsed_ms / sim_control_speed(&sim_ctl);
                    double wait_ms = target_wall - wall_elapsed;
                    if (wait_ms <= 0) break;
                    if (wait_ms > 50.0) wait_ms = 50.0;
                    usleep((useconds_t)(wait_ms * 1000.0));
                    ui_service_poll(&ui_svc);
                    shell_service_poll_input(&shell_svc);
                }
            }
        }

        /* Real-time pacing without the UI server (serial-socket mode,
         * --speed/--realtime, the shell's `speed` command): throttle the
         * simulation to wall-clock time at the sim_control speed ratio. */
        if (sim_control_pacing(&sim_ctl) && !ui_service_active(&ui_svc)) {
            double sim_elapsed_ms = (double)(sim_ns - pace_base_ns) / 1e6;
            double wall_elapsed = get_time_ms() - pace_t0;
            double target_wall = sim_elapsed_ms / sim_control_speed(&sim_ctl);
            double wait_ms = target_wall - wall_elapsed;
            if (wait_ms > 0) {
                if (wait_ms > 10.0) wait_ms = 10.0;
                usleep((useconds_t)(wait_ms * 1000.0));
            }
        }

        if (sim_ns <= progress_end_ns)
            progress_service_tick(&progress_svc, sim_ns,
                                  rf_byte_count, uart_byte_count);
    }

    /* --ui-record: the main loop has ended — the run's end, a test verdict,
     * a wall timeout or a restart — so close the recording now, with what
     * happened since the last broadcast. */
    /* The run's end for a power-state consumer (energest), before the
     * recording closes, so its last UI frames are in it.  Only with
     * power-state tracking on: other runs emit nothing new. */
    if (sim_runtime_power_states(&sim_rt)) {
        sim_observer_event_t stop = { .kind = SIM_OBS_SIM_STOP,
                                      .time_ns = sim_runtime_now_ns(&sim_rt),
                                      .mote_index = -1, .radio_idx = -1 };
        sim_runtime_emit(&sim_rt, &stop);
    }
    ui_service_set_stats(&ui_svc, rf_byte_count, uart_byte_count,
                         (int)radio_medium.next_frame_id + stat_rf_frames,
                         radio_bus.stats.frame_collided);
    ui_service_record_finish(&ui_svc, sim_ns,
                             (ui_service_restart_requested(&ui_svc) ||
                              g_restart_requested) ? "restart" : "end of run");

    /* Handle restart request from UI */
    if ((ui_service_restart_requested(&ui_svc) && ui_service_active(&ui_svc)) ||
        g_restart_requested) {
        printf("\n--- Restarting simulation (requested from %s) ---\n\n",
               g_restart_requested ? "the shell" : "UI");
        ui_service_clear_restart(&ui_svc);
        g_restart_requested = false;

        /* Destroy all nodes, with the control bundle detached until they
         * are booted again (a firmware-variable reader finds no slot). */
        sim_rt.control = NULL;
        for (int i = 0; i < node_count; i++)
            destroy_node(i);
        node_count = base_node_count;
        num_nodes = node_count;
        /* init_node sets it again if the restarted run has a native; one
         * that only an added node brought in should not keep the wakeup
         * path's native loops running. */
        have_native = false;

        /* Reset all global state */
        rf_byte_count = 0;
        uart_byte_count = 0;
        sim_rt.now_ns = 0;
        sim_eq_init(&sim_eq);
        /* The same-instant count belongs to the old run's clock. */
        sim_rt.spin_count = 0;
        sim_rt.spin_time_ns = INT64_MIN;
        sim_rt.stalled = false;
        stat_rf_frames = 0;
        radio_bus.stats.rx_direct = 0;
        radio_bus.stats.rx_queued = 0;
        radio_bus.stats.rx_drained = 0;
        radio_bus.stats.rx_dropped = 0;
        radio_bus.stats.rx_collided = 0;
        radio_bus.stats.frame_queued = 0;
        radio_bus.stats.frame_collided = 0;
        radio_bus.stats.frame_queue_full = 0;
        channels_dirty = false;
        memset(rf_pending, 0, sizeof(rf_pending));
        memset(emu_rx_queue, 0, sizeof(emu_rx_queue));
        memset(emu_rx_end_ns, 0, sizeof(emu_rx_end_ns));
        memset(tx_asm, 0, sizeof(tx_asm));
        memset(node_last_tx_ns, 0, sizeof(node_last_tx_ns));
        sim_radio_bus_reset_air(&radio_bus);
        memset(node_start_ns, 0, sizeof(node_start_ns));
        ui_service_reset(&ui_svc);  /* clear console rings + arm full-state */
        shell_service_on_restart(&shell_svc);
        /* The services attached on the first pass stay attached: each
         * forgets the old run in its on_restart (an overlay publishes an
         * empty layer at once, energest starts its counts again, the GDB
         * stubs close to be bound to the new nodes). */
        sim_service_restart_all(&sim_rt);
        memset(node_states, 0, sizeof(node_states));
        memset(obs_radio_state, 0, sizeof(obs_radio_state));
        tl_init(&timeline_svc.tl);
        extern void cc2538_rfcore_reset_rxfifo_overflows(void);
        cc2538_rfcore_reset_rxfifo_overflows();

        /* A restart is a new run, so it gets a new verdict.  The JSON test
         * is armed once, before the boot loop and above sim_restart:, so
         * re-arm it here; the JS engine is started again below the label,
         * so drop this run's. */
        if (config_loaded && config.has_test && !config.has_js_script)
            json_test_service_start(&json_test_svc, &config.test);
        if (use_js_engine) {
            js_test_destroy(&js_engine);
            js_test_svc.active = false;
        }

        goto sim_restart;
    }

    double t_end = get_time_ms();
    double elapsed_ms = t_end - t_start;
    csim_cli_simulated_ns = sim_ns > sim_start_ns ? sim_ns - sim_start_ns : 0;
    csim_cli_run_complete = cli_verdict_held || cli_end_paused || sim_ns >= end_ns;

    /* End-of-run JSON test resolution + "--- Test Results ---" report
     * (M35: json_test service).  Returns the process exit code. */
    int test_exit_code = json_test_report(&json_test_svc, sim_ns);
    if (g_run_dir.active) {
        /* A mote's own clock can be ahead of the kernel's when the run
         * stops; the run lasted until its last recorded event. */
        g_run_dir.simulation_time_ns =
            json_export_svc.max_t > sim_ns ? json_export_svc.max_t : sim_ns;
        g_run_dir.t_regressions = json_export_svc.t_regressions;
        if (config_loaded && config.has_test && !config.has_js_script)
            run_dir_record_conditions(&config.test);
        /* Scheduled actions the run ended before: accepted, not applied. */
        if (config_loaded && config.has_test)
            for (int a = action_idx; a < config.test.action_count; a++)
                run_dir_record_pending(&config.test.actions[a]);
    }
    /* Script verdict (shell service): the exit code says what kind of
     * failure it was (docs/shell.md "Exit codes"). */
    int shell_code = shell_service_report(&shell_svc, sim_ns - sim_start_ns);
    if (shell_code != 0)
        test_exit_code = shell_code;
    /* A run cut short by the wall clock reports that, whatever the
     * unfinished script says (SHELL_EXIT_WALL_TIME).  A --ui run whose test
     * was already decided was not cut short: the verdict stands. */
    if ((wall_timeout_hit && !ui_test_verdict_noted) ||
        shell_svc.wall_timeout_hit)
        test_exit_code = SHELL_EXIT_WALL_TIME;
    /* The time actually simulated, not the configured length: under --shell
     * the run is whatever the user ran, and a test script's TIMEOUT replaces
     * the config's timeout_ms (both as in Cooja), so sim_ms can be either
     * longer or shorter than the run.  v0.3.0 printed sim_ms here, and a
     * 60 s run of a config with timeout_ms: 1 reported "Simulated time: 1 ms".
     * A test's TIMEOUT and verdict are on the simulation clock, as in Cooja,
     * so a run with a test reports the clock (the time in its TEST PASSED
     * line); -t counts from the end of boot, so other runs report that. */
    bool test_run = use_js_engine || (config_loaded && config.has_test);
    int simulated_ms = (int)((test_run ? sim_ns : sim_ns - sim_start_ns) / MS_TO_NS);
    /* --save-config keeps the configured length: a reload must run what
     * this run was set to run, not stop where its test happened to end.
     * Under --shell the run is whatever the user ran. */
    int save_ms = (shell_enabled || script_path)
                  ? (int)((sim_ns - sim_start_ns) / MS_TO_NS) : sim_ms;

    /* JS test engine results */
    if (use_js_engine) {
        printf("\n--- JS Test Results ---\n");
        if (js_engine.finished == 1) {
            printf("  TEST PASSED (%lld ms simulated)\n",
                   (long long)(sim_ns / MS_TO_NS));
        } else {
            printf("  TEST FAILED: %s\n", js_test_fail_reason(&js_engine));
            test_exit_code = 1;
        }
        js_test_destroy(&js_engine);
        js_test_svc.active = false;  /* engine destroyed — stop feeding */
    }

    printf("\n--- Simulation complete ---\n");

    /* Snapshot of what ran, not of what was loaded (save_live_config). */
    if (save_config_path &&
        save_live_config(save_config_path, save_ms > 0 ? save_ms : sim_ms,
                         sim_ns, 0) != 0)
        test_exit_code = 1;
    pcap_service_close(&pcap_svc);
    extern void msp430_timer_dump_ccr_counts(void);
    msp430_timer_dump_ccr_counts();
    extern int msp430_gpio_get_isr_count(void);
    printf("  GPIO ISR count: %d\n", msp430_gpio_get_isr_count());
    if (pc_trace_on()) {
        int fw_cc2420_tx = 0, fw_eb_process = 0, fw_queue_add = 0;
        msp430_elf_mote_pc_trace_counts(&fw_cc2420_tx, &fw_eb_process,
                                        &fw_queue_add);
        printf("  FW cc2420_transmit=%d eb_process=%d queue_add=%d\n",
               fw_cc2420_tx, fw_eb_process, fw_queue_add);
    }
    /* Dump SFD timestamp and Timer B state for TSCH debugging (M58: the
     * per-node MSP430 chip-memory reads moved behind dump_diagnostics; a NULL
     * op means "not an MSP430 mote", the type-blind replacement for the old
     * NODE_MSP430 gate). */
    for (int i = 0; i < node_count; i++) {
        const sim_mote_t *m = &mote_store[i];
        if (m->ops->dump_diagnostics)
            m->ops->dump_diagnostics(m, SIM_MOTE_DIAG_SFD_TIMERB);
    }
    /* Dump TSCH state for Z1 nodes (firmware-specific addresses) */
    for (int i = 0; i < node_count; i++) {
        const sim_mote_t *m = &mote_store[i];
        if (m->ops->dump_diagnostics)
            m->ops->dump_diagnostics(m, SIM_MOTE_DIAG_TSCH_STATE);
    }
    printf("  Total RF bytes: %d\n", rf_byte_count);
    printf("  Total UART bytes: %d\n", uart_byte_count);
    printf("  Emu RX frames: %d direct, %d queued, %d drained, %d dropped, %d collided\n",
           radio_bus.stats.rx_direct, radio_bus.stats.rx_queued, radio_bus.stats.rx_drained,
           radio_bus.stats.rx_dropped, radio_bus.stats.rx_collided);
    for (int i = 0; i < node_count; i++) {
        /* M58: the MSP byte-queue counters are runner-side (incremented in the
         * bus-host RX path), so this stays here; gate on the diagnostics-op
         * presence (⟺ MSP430, incl. Z1) instead of the NODE_MSP430 type. */
        if (!mote_store[i].ops->dump_diagnostics) continue;
        printf("  Node %d MSP byte queue: pushed=%llu popped=%llu\n",
               nodes[i].id,
               (unsigned long long)stat_msp_byte_push[i],
               (unsigned long long)stat_msp_byte_pop[i]);
    }
    printf("  MSP byte queue 2->1: pushed=%llu popped=%llu\n",
           (unsigned long long)stat_msp_byte_push_2_to_1,
           (unsigned long long)stat_msp_byte_pop_2_to_1);
    printf("  Native RX frames queued: %d\n", radio_bus.stats.frame_queued);
    printf("  Native RX frames collided: %d\n", radio_bus.stats.frame_collided);
    printf("  Native RX frames queue full: %d\n", radio_bus.stats.frame_queue_full);
    /* M59: the global (process-wide, not per-node) RF stat getters stay as
     * single runner calls, reached via neutral extern declarations so no chip
     * header is pinned for them. */
    extern int cc2538_rfcore_get_rxfifo_overflows(void);
    printf("  CC2538 RXFIFO overflows: %d\n", cc2538_rfcore_get_rxfifo_overflows());
    { int s,c,rej,ov,cg,cb,dr;
      extern void cc2420_get_rx_stats(int *, int *, int *, int *, int *, int *, int *);
      extern int cc2420_get_auto_ack_count(void);
      cc2420_get_rx_stats(&s,&c,&rej,&ov,&cg,&cb,&dr);
      printf("  CC2420 RX: started=%d completed=%d rejected=%d overflow=%d crc_ok=%d crc_fail=%d dropped=%d auto_ack=%d\n",
             s,c,rej,ov,cg,cb,dr, cc2420_get_auto_ack_count());
    }
    /* Per-node CC2420 stats (M58: behind dump_diagnostics) */
    for (int i = 0; i < node_count; i++) {
        const sim_mote_t *m = &mote_store[i];
        if (m->ops->dump_diagnostics)
            m->ops->dump_diagnostics(m, SIM_MOTE_DIAG_CC2420_STATS);
    }

    /* Dump MSP430 neighbor tables for debugging (M58) */
    for (int i = 0; i < node_count; i++) {
        const sim_mote_t *m = &mote_store[i];
        if (m->ops->dump_diagnostics)
            m->ops->dump_diagnostics(m, SIM_MOTE_DIAG_NEIGHBOR_TABLE);
    }

    /* Dump SR table from border-router (Node 1 = first MSP430) (M58: the op
     * filters to node 1 internally) */
    for (int i = 0; i < node_count; i++) {
        const sim_mote_t *m = &mote_store[i];
        if (m->ops->dump_diagnostics)
            m->ops->dump_diagnostics(m, SIM_MOTE_DIAG_SR_TABLE);
    }

    int64_t total_node_cycles = 0;
    int64_t total_node_instructions = 0;
    /* M60: pass 1 reads per-node stats (PC via the op, NULL ⇒ 0 for
     * non-MSP430) + accumulates totals.  Destroy is split into pass 2 so the
     * runner reads no chip state mid-teardown and needs no plat.msp access. */
    for (int i = 0; i < node_count; i++) {
        const sim_mote_t *m = &mote_store[i];
        uint32_t cur_pc = m->ops->program_counter ? m->ops->program_counter(m) : 0;
        printf("  Node %d [%s]: %lld cycles, %lld instructions, PC=0x%04x\n",
               nodes[i].id, node_type_str(i),
               (long long)node_cycles(i), (long long)node_instructions(i),
               cur_pc);
        if (m->ops->dump_diagnostics)
            m->ops->dump_diagnostics(m, SIM_MOTE_DIAG_TRUSTZONE);
        total_node_cycles += node_cycles(i);
        total_node_instructions += node_instructions(i);
    }
    /* The nodes go now, but observers still get events (the CPU snapshots
     * below): detach the control bundle first, so a firmware-variable
     * reader (sim_fwvar, an overlay) finds no slot to read instead of a
     * freed CPU. */
    sim_rt.control = NULL;
    for (int i = 0; i < node_count; i++)
        destroy_node(i);

    /* Serial socket: use child exit status as test result */
    if (sim_external_command_exited(&external_cmd)) {
        int st = sim_external_command_status(&external_cmd);
        printf("\n--- Serial Socket Test Results ---\n");
        if (st == 0) {
            printf("  TEST PASSED (external command exited 0)\n");
        } else {
            printf("  TEST FAILED (external command exited %d)\n", st);
            test_exit_code = st;
        }
    }
    /* Final CPU power-time snapshot per mote, before services tear down (an
     * energy service reads it in its destroy).  Only when radio-state tracking
     * is on (a plugin is loaded); the mote op is NULL for kinds with no CPU
     * power model (native/JS), which are simply skipped. */
    if (sim_runtime_radio_state_tracking(&sim_rt)) {
        for (int i = 0; i < node_count; i++) {
            const sim_mote_t *m = &mote_store[i];
            if (!m->ops->cpu_power_ns) continue;
            int64_t active_ns = 0, lpm_ns = 0;
            m->ops->cpu_power_ns(m, &active_ns, &lpm_ns);
            emit_cpu_state_obs(i, sim_runtime_now_ns(&sim_rt), active_ns, lpm_ns);
        }
    }

    /* Debug aid: dump the published plugin UI panels (CSIM_DUMP_PANELS=1).
     * Lets the panel data path be verified headlessly, with no browser. */
    if (getenv("CSIM_DUMP_PANELS")) {
        char *pj = sim_runtime_ui_panels_json(&sim_rt);
        /* Flush stdout first: piped, it is block-buffered and its pending
         * text would otherwise split this line (2>&1 | sed '^UI panels'). */
        fflush(stdout);
        fprintf(stderr, "UI panels: %s\n", pj ? pj : "(none)");
        free(pj);
    }

    ss_cleanup();
    /* A service whose result failed (energest: a cross-check, a file it
     * could not write) fails the run; it printed why. */
    if (sim_runtime_service_failures(&sim_rt) && test_exit_code == 0)
        test_exit_code = 1;

    /* Cleanup UI server (and finish a --ui-record document).  A recording
     * that could not be written fails the run, like a failed --save-config:
     * the file is not the run it claims to be. */
    ui_service_destroy(&ui_svc);
    if (ui_service_record_failed(&ui_svc) && test_exit_code == 0)
        test_exit_code = 1;

    /* Time stopped at one instant (the kernel's same-instant guard ended
     * the run): a guest failure, whatever the test's verdict says. */
    if (sim_runtime_stalled(&sim_rt)) {
        const sim_event_t *ev = &sim_rt.stall_event;
        printf("\nRun ended: simulated time stopped at %.9f s",
               (double)sim_runtime_now_ns(&sim_rt) / 1e9);
        if (ev->node_idx >= 0 && ev->node_idx < MAX_NODES)
            printf(": node %d kept it there", mote_node_id(ev->node_idx));
        printf(" (%llu events in a row at that instant)\n",
               (unsigned long long)sim_rt.spin_count);
        test_exit_code = SHELL_EXIT_GUEST;
    }

    if (phase_timing_on()) {
        printf("\n--- Phase Timing (CSIM_PHASE_TIMING=1) ---\n");
        printf("  step (CPU):    %7.1f ms (%4.1f%%)\n",
               time_step, 100.0 * time_step / elapsed_ms);
        printf("  kernel/other:  %7.1f ms (%4.1f%%)\n",
               elapsed_ms - time_step,
               100.0 * (elapsed_ms - time_step) / elapsed_ms);
    }

    printf("\n--- Performance ---\n");
    printf("  Wall-clock time:  %.1f ms (%.2f s)\n", elapsed_ms, elapsed_ms / 1000.0);
    printf("  Simulated time:   %d ms (%.1f s)\n", simulated_ms, simulated_ms / 1000.0);
    double speedup = simulated_ms / elapsed_ms;
    printf("  Speed ratio:      %.1fx real-time (%d nodes, 1 thread)\n",
           speedup, node_count);
    printf("  Total cycles:     %lld across %d nodes\n",
           (long long)total_node_cycles, node_count);
    printf("  Total instrs:     %lld across %d nodes\n",
           (long long)total_node_instructions, node_count);
    double mips = total_node_instructions / (elapsed_ms * 1000.0);
    printf("  Throughput:       %.1f MIPS (total), %.1f MIPS (per-node)\n",
           mips, mips / node_count);

    return test_exit_code;
}

/* --- --seeds: one run per seed, each in its own process and run directory,
 * and an aggregate that never conceals a failed seed (agent-sim M4). ------ */

static int parse_seeds(const char *spec, int *out, int cap) {
    int n = 0;
    const char *p = spec;
    while (*p) {
        char *end;
        long a = strtol(p, &end, 10);
        if (end == p) return -1;
        long b = a;
        if (*end == '-') { p = end + 1; b = strtol(p, &end, 10); if (end == p) return -1; }
        if (a == 0 || b == 0 || b < a || b - a > 1000) return -1;
        for (long s = a; s <= b; s++) { if (n >= cap) return -1; out[n++] = (int)s; }
        p = end;
        if (*p == ',') p++;
        else if (*p) return -1;
    }
    return n;
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)len, f); fclose(f);
    buf[got] = '\0';
    return buf;
}

/* Aggregate the same path of every seed's metrics: numbers become
 * {mean, min, max, per_seed}, objects recurse on the keys all seeds share,
 * anything else keeps the first seed's value. */
static cJSON *aggregate_values(cJSON **vals, int n) {
    bool all_num = true, all_obj = true;
    for (int i = 0; i < n; i++) {
        if (!vals[i]) return NULL;
        if (!cJSON_IsNumber(vals[i])) all_num = false;
        if (!cJSON_IsObject(vals[i])) all_obj = false;
    }
    if (all_num) {
        cJSON *o = cJSON_CreateObject();
        double sum = 0, mn = vals[0]->valuedouble, mx = mn;
        cJSON *per = cJSON_CreateArray();
        for (int i = 0; i < n; i++) {
            double v = vals[i]->valuedouble;
            sum += v; if (v < mn) mn = v; if (v > mx) mx = v;
            cJSON_AddItemToArray(per, cJSON_CreateNumber(v));
        }
        cJSON_AddNumberToObject(o, "mean", sum / n);
        cJSON_AddNumberToObject(o, "min", mn);
        cJSON_AddNumberToObject(o, "max", mx);
        cJSON_AddItemToObject(o, "per_seed", per);
        return o;
    }
    if (all_obj) {
        cJSON *o = cJSON_CreateObject();
        cJSON *k;
        cJSON_ArrayForEach(k, vals[0]) {
            cJSON *sub[64];
            if (n > 64) break;
            bool shared = true;
            for (int i = 0; i < n; i++) {
                sub[i] = cJSON_GetObjectItemCaseSensitive(vals[i], k->string);
                if (!sub[i]) shared = false;
            }
            if (!shared) continue;
            cJSON *a = aggregate_values(sub, n);
            if (a) cJSON_AddItemToObject(o, k->string, a);
        }
        return o;
    }
    return cJSON_Duplicate(vals[0], 1);
}

/* How to re-run this program for --seeds: test_runner's main sets them (its
 * argv[0] and the mode word); another host of the runner (cngsim has its own
 * command line) leaves the path NULL and --seeds is refused there. */
const char *csim_program_path = NULL;
const char *csim_program_mode = "test";

static int run_seeds(int argc, char **argv, const char *spec, const char *dir, bool overwrite) {
    int seeds[64];
    int n = parse_seeds(spec, seeds, 64);
    if (n <= 0) {
        fprintf(stderr, "--seeds: expected a list such as 1,2,3 or 1-5 (non-zero, at most 64), got '%s'\n", spec);
        return SHELL_EXIT_INVALID;
    }
    if (!dir) { fprintf(stderr, "--seeds: needs --run-dir DIR (one directory per seed under it)\n"); return SHELL_EXIT_INVALID; }
    if (!csim_program_path) {
        fprintf(stderr, "--seeds: only test_runner can re-run itself; under cngsim run the seeds one at a time\n");
        return SHELL_EXIT_INVALID;
    }
    char path[1200];
    snprintf(path, sizeof(path), "%s/aggregate.json", dir);
    if (!overwrite && access(path, F_OK) == 0) {
        fprintf(stderr, "--run-dir %s already holds a finished seeds run (aggregate.json); "
                        "use a fresh directory or --overwrite\n", dir);
        return SHELL_EXIT_INVALID;
    }
    if (mkdir(dir, 0777) != 0 && errno != EEXIST) {
        fprintf(stderr, "--run-dir: cannot create %s: %s\n", dir, strerror(errno));
        return SHELL_EXIT_INVALID;
    }
    cJSON *results[64] = {0};
    int codes[64];
    int exit_code = 0;
    int passes = 0, fails = 0, other = 0;
    double wall0 = get_time_ms();
    for (int s = 0; s < n; s++) {
        char seed_dir[1100], seed_arg[16], log_path[1200];
        snprintf(seed_dir, sizeof(seed_dir), "%s/seed-%d", dir, seeds[s]);
        snprintf(seed_arg, sizeof(seed_arg), "%d", seeds[s]);
        mkdir(seed_dir, 0777);
        snprintf(log_path, sizeof(log_path), "%s/console.log", seed_dir);
        /* the child's argv: ours without --seeds/--seed/--run-dir, plus this seed's */
        char *cargv[256]; int ca = 0;
        cargv[ca++] = (char *)csim_program_path;
        cargv[ca++] = (char *)csim_program_mode;
        for (int i = 0; i < argc && ca < 250; i++) {
            if ((strcmp(argv[i], "--seeds") == 0 || strcmp(argv[i], "--seed") == 0 ||
                 strcmp(argv[i], "--run-dir") == 0) && i + 1 < argc) { i++; continue; }
            if (strncmp(argv[i], "--seeds=", 8) == 0 || strncmp(argv[i], "--seed=", 7) == 0 ||
                strncmp(argv[i], "--run-dir=", 10) == 0) continue;
            cargv[ca++] = argv[i];
        }
        cargv[ca++] = "--seed"; cargv[ca++] = seed_arg;
        cargv[ca++] = "--run-dir"; cargv[ca++] = seed_dir;
        if (overwrite) cargv[ca++] = "--overwrite";
        cargv[ca] = NULL;
        fflush(stdout); fflush(stderr);
        pid_t pid = fork();
        if (pid < 0) { fprintf(stderr, "--seeds: fork: %s\n", strerror(errno)); return 4; }
        if (pid == 0) {
            int fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
            execvp(csim_program_path, cargv);
            fprintf(stderr, "--seeds: cannot re-run %s: %s\n", csim_program_path, strerror(errno));
            _exit(126);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        codes[s] = WIFEXITED(status) ? WEXITSTATUS(status) : 4;
        char rpath[1300];
        snprintf(rpath, sizeof(rpath), "%s/result.json", seed_dir);
        char *txt = read_file(rpath);
        results[s] = txt ? cJSON_Parse(txt) : NULL;
        free(txt);
        const char *verdict = "inconclusive", *reason = "simulator_error";
        double sim_s = 0;
        if (results[s]) {
            cJSON *v = cJSON_GetObjectItemCaseSensitive(results[s], "verdict");
            cJSON *r = cJSON_GetObjectItemCaseSensitive(results[s], "termination_reason");
            cJSON *t = cJSON_GetObjectItemCaseSensitive(results[s], "simulation_time_ns");
            if (cJSON_IsString(v)) verdict = v->valuestring;
            if (cJSON_IsString(r)) reason = r->valuestring;
            if (cJSON_IsNumber(t)) sim_s = t->valuedouble / 1e9;
        }
        if (strcmp(verdict, "pass") == 0) passes++; else if (strcmp(verdict, "fail") == 0) fails++; else other++;
        if (codes[s] != 0 && exit_code == 0) exit_code = codes[s];
        printf("seed %d: %s (%s, exit %d, %.1f s simulated) -> %s\n", seeds[s], verdict, reason,
               codes[s], sim_s, seed_dir);
        fflush(stdout);
    }
    /* aggregate.json */
    cJSON *agg = cJSON_CreateObject();
    cJSON *first = NULL;
    for (int s = 0; s < n && !first; s++) first = results[s];
    const char *copy[] = { "protocol", "simulator", "version", "commit", NULL };
    for (int k = 0; copy[k]; k++) {
        cJSON *it = first ? cJSON_GetObjectItemCaseSensitive(first, copy[k]) : NULL;
        if (it) cJSON_AddItemToObject(agg, copy[k], cJSON_Duplicate(it, 1));
    }
    cJSON_AddBoolToObject(agg, "aggregate", 1);
    cJSON_AddStringToObject(agg, "run_dir", dir);
    cJSON_AddStringToObject(agg, "verdict", (fails || other) ? (fails ? "fail" : "inconclusive") : "pass");
    cJSON_AddNumberToObject(agg, "exit_code", exit_code);
    cJSON_AddNumberToObject(agg, "wall_ms", get_time_ms() - wall0);
    cJSON *arr = cJSON_AddArrayToObject(agg, "seeds");
    for (int s = 0; s < n; s++) {
        cJSON *e = cJSON_CreateObject();
        char rel[64]; snprintf(rel, sizeof(rel), "seed-%d", seeds[s]);
        cJSON_AddNumberToObject(e, "seed", seeds[s]);
        cJSON_AddStringToObject(e, "run_dir", rel);
        cJSON_AddNumberToObject(e, "exit_code", codes[s]);
        const char *keys[] = { "verdict", "termination_reason", "simulation_time_ns", "wall_ms", "error", NULL };
        for (int k = 0; keys[k]; k++) {
            cJSON *it = results[s] ? cJSON_GetObjectItemCaseSensitive(results[s], keys[k]) : NULL;
            if (it) cJSON_AddItemToObject(e, keys[k], cJSON_Duplicate(it, 1));
        }
        if (!results[s]) cJSON_AddStringToObject(e, "verdict", "inconclusive");
        cJSON_AddItemToArray(arr, e);
    }
    /* metrics: every metric all seeds report, its value aggregated leaf by leaf */
    cJSON *metrics = cJSON_AddObjectToObject(agg, "metrics");
    if (first) {
        cJSON *fm = cJSON_GetObjectItemCaseSensitive(first, "metrics");
        cJSON *m;
        cJSON_ArrayForEach(m, fm) {
            cJSON *vals[64]; bool all = true;
            for (int s = 0; s < n; s++) {
                cJSON *sm = results[s] ? cJSON_GetObjectItemCaseSensitive(results[s], "metrics") : NULL;
                cJSON *it = sm ? cJSON_GetObjectItemCaseSensitive(sm, m->string) : NULL;
                vals[s] = it ? cJSON_GetObjectItemCaseSensitive(it, "value") : NULL;
                if (!vals[s]) all = false;
            }
            cJSON *o = cJSON_CreateObject();
            const char *copy2[] = { "unit", "definition", NULL };
            for (int k = 0; copy2[k]; k++) {
                cJSON *it = cJSON_GetObjectItemCaseSensitive(m, copy2[k]);
                if (it) cJSON_AddItemToObject(o, copy2[k], cJSON_Duplicate(it, 1));
            }
            if (all) {
                cJSON *a = aggregate_values(vals, n);
                if (a) cJSON_AddItemToObject(o, "value", a);
                cJSON_AddStringToObject(o, "aggregation", "every numeric leaf of value across the seeds: mean, min, max and per_seed in seed order");
            } else {
                cJSON_AddNullToObject(o, "value");
                cJSON_AddStringToObject(o, "aggregation", "not every seed reported this metric");
            }
            cJSON_AddItemToObject(metrics, m->string, o);
        }
    }
    char *out = cJSON_Print(agg);
    FILE *f = fopen(path, "w");
    if (f && out) { fputs(out, f); fputc('\n', f); }
    if (f) fclose(f);
    free(out);
    cJSON_Delete(agg);
    for (int s = 0; s < n; s++) cJSON_Delete(results[s]);
    printf("seeds: %d pass, %d fail, %d inconclusive -> %s (exit %d)\n", passes, fails, other, path, exit_code);
    return exit_code;
}

/* Entry point.  --run-dir is claimed before anything else so that every way
 * a run can end — a bad flag, a config that does not load, an assertion, the
 * wall clock — leaves a result.json saying which (docs/design/agent-plan.md). */
int run_mixed_multinode_test(int argc, char **argv) {
    const char *dir = NULL, *seeds = NULL;
    bool overwrite = false, cpu_events = false;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--run-dir") == 0 && i + 1 < argc) dir = argv[++i];
        else if (strncmp(argv[i], "--run-dir=", 10) == 0) dir = argv[i] + 10;
        else if (strcmp(argv[i], "--overwrite") == 0) overwrite = true;
        else if (strcmp(argv[i], "--cpu-events") == 0) cpu_events = true;
        else if (strcmp(argv[i], "--seeds") == 0 && i + 1 < argc) seeds = argv[++i];
        else if (strncmp(argv[i], "--seeds=", 8) == 0) seeds = argv[i] + 8;
    }
    if (seeds) return run_seeds(argc, argv, seeds, dir, overwrite);
    memset(&g_run_dir, 0, sizeof(g_run_dir));
    g_cpu_events = cpu_events;
    if (cpu_events && !dir) {
        fprintf(stderr, "--cpu-events: only meaningful with --run-dir\n");
        return SHELL_EXIT_INVALID;
    }
    if (overwrite && !dir) {
        fprintf(stderr, "--overwrite: only meaningful with --run-dir\n");
        return SHELL_EXIT_INVALID;
    }
    if (dir && run_dir_begin(&g_run_dir, dir, overwrite, get_time_ms()) != 0)
        return SHELL_EXIT_INVALID;

    int rc = run_mixed_multinode_inner(argc, argv);

    if (g_run_dir.active) {
        json_export_close(&json_export_svc);
        if (run_dir_finish(&g_run_dir, rc, get_time_ms()) != 0 && rc == 0)
            rc = 4;   /* simulator_error: the evidence could not be written */
    }
    metrics_service_stop(&metrics_svc);
    return rc;
}
