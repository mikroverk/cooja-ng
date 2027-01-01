/*
 * Implementation of the events.ndjson exporter — see
 * include/sim/json_export_service.h.
 */
#include "json_export_service.h"
#include "sim_observer.h"
#include "sim_runtime.h"

#include <inttypes.h>
#include <string.h>

/* Indices into svc->seen[] — one per observation type the exporter can write,
 * so capabilities and the run's evidence name the same set. */
enum { OBS_LOG, OBS_TX, OBS_RADIO, OBS_LED, OBS_ACTION, OBS_MOTE_ADDED,
       OBS_MOTE_REMOVED, OBS_INTERFERENCE, OBS_CPU };

/* --- Time in state (agent-sim M4) ---------------------------------------
 * Every radio-state and CPU-mode transition closes the slot's open dwell
 * and opens the next; the sums are what result.json reports.  Nothing is
 * sampled: the file's transitions and these sums come from the same events,
 * so a reader summing events.ndjson reproduces the metric exactly. */
static const char *const RADIO_NAMES[5] = { "off", "on", "tx", "rx", "interfered" };
/* SIM_CPU_MODE_* in order: active, MSP430 LPM0..4, Cortex-M WFI/WFE sleep,
 * CC2538 deep sleep PM1..PM3. */
static const char *const CPU_NAMES[SIM_CPU_MODE_COUNT] = {
    "active", "lpm0", "lpm1", "lpm2", "lpm3", "lpm4", "sleep", "pm1", "pm2", "pm3" };

static void dwell_reset(json_export_service_t *svc, int slot) {
    svc->radio_state[slot] = -1;
    svc->cpu_mode[slot] = -1;
    memset(svc->radio_ns[slot], 0, sizeof(svc->radio_ns[slot]));
    memset(svc->cpu_ns[slot], 0, sizeof(svc->cpu_ns[slot]));
    svc->have_cpu_totals[slot] = false;
}
static void radio_dwell(json_export_service_t *svc, int slot, int state, int64_t t) {
    if (slot < 0 || slot >= JSON_EXPORT_MAX_NODES) return;
    int cur = svc->radio_state[slot];
    if (cur >= 0 && t > svc->radio_since[slot])
        svc->radio_ns[slot][cur] += t - svc->radio_since[slot];
    svc->radio_state[slot] = (int8_t)state;
    svc->radio_since[slot] = t;
    if (t > svc->end_ns) svc->end_ns = t;
}
static void cpu_dwell(json_export_service_t *svc, int slot, int mode, int64_t t) {
    if (slot < 0 || slot >= JSON_EXPORT_MAX_NODES) return;
    int cur = svc->cpu_mode[slot];
    if (cur >= 0 && t > svc->cpu_since[slot])
        svc->cpu_ns[slot][cur] += t - svc->cpu_since[slot];
    svc->cpu_mode[slot] = (int8_t)mode;
    svc->cpu_since[slot] = t;
    if (t > svc->end_ns) svc->end_ns = t;
}

int json_export_open(json_export_service_t *svc, const char *path) {
    memset(svc, 0, sizeof(*svc));
    for (int i = 0; i < JSON_EXPORT_MAX_NODES; i++) dwell_reset(svc, i);
    svc->f = fopen(path, "w");
    if (!svc->f) {
        fprintf(stderr, "  events: failed to open %s for writing\n", path);
        return -1;
    }
    svc->path = path;
    return 0;
}

bool json_export_is_open(const json_export_service_t *svc) {
    return svc->f != NULL;
}

int64_t json_export_last_seq(const json_export_service_t *svc) {
    return svc->next_seq - 1;
}

void json_export_close(json_export_service_t *svc) {
    if (svc->f) {
        fclose(svc->f);
        svc->f = NULL;
    }
}

void json_export_write_escaped(FILE *out, const char *s, int len) {
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"')       fputs("\\\"", out);
        else if (c == '\\') fputs("\\\\", out);
        else if (c == '\n') fputs("\\n", out);
        else if (c == '\t') fputs("\\t", out);
        else if (c < 0x20 || c >= 0x7f) fprintf(out, "\\u%04x", c);
        else fputc(c, out);
    }
}

/* Every event opens the same way; the caller appends its fields and "}\n". */
static void event_open(json_export_service_t *svc, const char *type,
                       int64_t t_ns, int slot, int node, int obs) {
    /* Stamps are written as they are and a step backwards within a node is
     * counted (result.json event_time_regressions, the number the protocol's
     * E1 rule lets a simulator declare).  They happen on ARM nodes: a core
     * that overshoots its slice horizon is wound back to it (issue #76), so
     * the kernel's own clock for that node steps back by the overshoot and
     * every later stamp — log lines included — is earlier than the ones
     * printed during the overrun; and a cc2538 frame's bus end stamp (`tx`)
     * is 351 us after the chip's own TX-to-RX change.  Raising a stamp to the
     * previous one was tried and withdrawn: it moved cpu and radio changes by
     * milliseconds onto the late log stamps and put the energest agreement
     * off by up to 57 ticks. */
    if (slot >= 0 && slot < JSON_EXPORT_MAX_NODES) {
        if (t_ns < svc->last_t[slot]) svc->t_regressions++;
        else svc->last_t[slot] = t_ns;
    }
    svc->seen[obs] = true;
    if (t_ns > svc->max_t) svc->max_t = t_ns;
    fprintf(svc->f, "{\"type\":\"%s\",\"t\":%" PRId64, type, t_ns);
    if (node >= 0) fprintf(svc->f, ",\"node\":%d", node);
    fprintf(svc->f, ",\"seq\":%" PRId64, svc->next_seq++);
}

void json_export_action(json_export_service_t *svc, int64_t t_ns, int node,
                        const char *name, int action_seq, const char *args) {
    if (!svc->f) return;
    event_open(svc, "action", t_ns, -1, node, OBS_ACTION);
    fprintf(svc->f, ",\"name\":\"%s\",\"action_seq\":%d", name, action_seq);
    if (args && *args) fprintf(svc->f, ",\"args\":%s", args);
    fputs("}\n", svc->f);
}

/* slot -> Cooja node id.  Learned from the stream itself (mote_added and log
 * events carry it), so it is right even while a slot is being (re)built. */
static int node_id_of(json_export_service_t *svc, sim_runtime_t *sim,
                      int mote_index) {
    if (mote_index >= 0 && mote_index < JSON_EXPORT_MAX_NODES &&
        svc->node_id[mote_index] > 0)
        return svc->node_id[mote_index];
    const sim_mote_t *m = sim_runtime_mote(sim, mote_index);
    return m ? m->id : -1;
}

static void learn_node_id(json_export_service_t *svc, int slot, int node_id) {
    if (slot >= 0 && slot < JSON_EXPORT_MAX_NODES && node_id > 0)
        svc->node_id[slot] = node_id;
}

static void json_export_on_event(sim_runtime_t *sim, void *state,
                                 const sim_observer_event_t *ev) {
    json_export_service_t *svc = (json_export_service_t *)state;
    if (!svc || !svc->f) return;
    int slot = ev->mote_index;

    switch (ev->kind) {
    case SIM_OBS_MOTE_ADDED:
        learn_node_id(svc, slot, ev->u.mote.node_id);
        if (slot >= 0 && slot < JSON_EXPORT_MAX_NODES) {
            svc->last_t[slot] = 0;   /* a rebuilt slot starts a new history */
            memset(svc->leds[slot], 0, sizeof(svc->leds[slot]));
            dwell_reset(svc, slot);
            /* A node starts with its radio off and its core executing (boot),
             * so the sums cover its whole lifetime, not only the time after
             * the first transition. */
            radio_dwell(svc, slot, 0 /* off */, ev->time_ns);
            cpu_dwell(svc, slot, 0 /* active */, ev->time_ns);
        }
        event_open(svc, "mote_added", ev->time_ns, slot,
                   node_id_of(svc, sim, slot), OBS_MOTE_ADDED);
        fputs("}\n", svc->f);
        break;
    case SIM_OBS_MOTE_REMOVED:
        event_open(svc, "mote_removed", ev->time_ns, slot,
                   node_id_of(svc, sim, slot), OBS_MOTE_REMOVED);
        fputs("}\n", svc->f);
        break;
    case SIM_OBS_MOTE_LOG_LINE:
        learn_node_id(svc, slot, ev->u.log_line.node_id);
        event_open(svc, "log", ev->time_ns, slot, ev->u.log_line.node_id,
                   OBS_LOG);
        fputs(",\"line\":\"", svc->f);
        json_export_write_escaped(svc->f, ev->u.log_line.line,
                                  ev->u.log_line.len);
        fputs("\"}\n", svc->f);
        break;
    case SIM_OBS_RADIO_TX_END:
        /* Only frames the emitter described (len > 0): the UI timeline's
         * TX marks carry no length and are not frames on record.  `t` is the
         * end of the frame (when it became known), `start` when it began. */
        if (ev->u.radio.len <= 0) break;
        event_open(svc, "tx", ev->time_ns, slot, node_id_of(svc, sim, slot), OBS_TX);
        fprintf(svc->f, ",\"start\":%" PRId64 ",\"ch\":%d,\"len\":%d",
                ev->u.radio.start_ns, ev->u.radio.channel, ev->u.radio.len);
        if (ev->u.radio.data) {
            fputs(",\"frame\":\"", svc->f);
            for (int i = 0; i < ev->u.radio.len; i++)
                fprintf(svc->f, "%02x", ev->u.radio.data[i]);
            fputc('"', svc->f);
        }
        fputs("}\n", svc->f);
        break;
    case SIM_OBS_RADIO_STATE: {
        int st = ev->u.radio_state.state;
        if (st < 0 || st > 4) break;
        radio_dwell(svc, slot, st, ev->time_ns);
        if (st > 3) break;   /* INTF is reported as `interference` */
        event_open(svc, "radio", ev->time_ns, slot, node_id_of(svc, sim, slot),
                   OBS_RADIO);
        fprintf(svc->f, ",\"state\":\"%s\"}\n", RADIO_NAMES[st]);
        break;
    }
    case SIM_OBS_CPU_TRANSITION: {
        int mode = ev->u.cpu_mode.mode;
        if (mode < 0 || mode >= SIM_CPU_MODE_COUNT) break;
        cpu_dwell(svc, slot, mode, ev->time_ns);
        if (!svc->cpu_events) break;
        event_open(svc, "cpu", ev->time_ns, slot, node_id_of(svc, sim, slot),
                   OBS_CPU);
        fprintf(svc->f, ",\"state\":\"%s\"}\n", CPU_NAMES[mode]);
        break;
    }
    case SIM_OBS_CPU_STATE:
        /* End-of-run totals from the core's own accounting: the cross-check
         * for the transition sums, not an event. */
        if (slot < 0 || slot >= JSON_EXPORT_MAX_NODES) break;
        svc->have_cpu_totals[slot] = true;
        svc->cpu_total_active_ns[slot] = ev->u.cpu.active_ns;
        svc->cpu_total_lpm_ns[slot] = ev->u.cpu.lpm_ns;
        break;
    case SIM_OBS_SIM_STOP:
        if (ev->time_ns > svc->end_ns) svc->end_ns = ev->time_ns;
        break;
    case SIM_OBS_LED_CHANGED: {
        if (slot < 0 || slot >= JSON_EXPORT_MAX_NODES) break;
        int li = ev->u.led.led_index;
        if (li < 0 || li >= JSON_EXPORT_MAX_LEDS) break;
        svc->leds[slot][li] = ev->u.led.on ? 1 : 0;
        event_open(svc, "led", ev->time_ns, slot, node_id_of(svc, sim, slot),
                   OBS_LED);
        fputs(",\"leds\":[", svc->f);
        for (int l = 0; l < JSON_EXPORT_MAX_LEDS; l++)
            fprintf(svc->f, "%s%d", l ? "," : "", svc->leds[slot][l]);
        fputs("]}\n", svc->f);
        break;
    }
    case SIM_OBS_RADIO_INTERFERENCE:
        event_open(svc, "interference", ev->time_ns, slot,
                   node_id_of(svc, sim, slot), OBS_INTERFERENCE);
        fputs("}\n", svc->f);
        break;
    default:
        break;
    }
}

/* Host vtable: init adopts the already-opened exporter, like pcap. */
/* result.json `metrics`: see json_export_service.h. */
int json_export_write_metrics(void *state, FILE *out, int64_t end_ns) {
    json_export_service_t *svc = (json_export_service_t *)state;
    if (end_ns < svc->end_ns) end_ns = svc->end_ns;
    /* Close every open dwell at the end of the run (idempotent: a dwell
     * closed here reopens at end_ns with nothing to add). */
    for (int s = 0; s < JSON_EXPORT_MAX_NODES; s++) {
        if (svc->radio_state[s] >= 0) radio_dwell(svc, s, svc->radio_state[s], end_ns);
        if (svc->cpu_mode[s] >= 0)    cpu_dwell(svc, s, svc->cpu_mode[s], end_ns);
    }
    bool any_radio = false, any_cpu = false;
    for (int s = 0; s < JSON_EXPORT_MAX_NODES; s++) {
        if (svc->radio_state[s] >= 0) any_radio = true;
        if (svc->cpu_mode[s] >= 0)    any_cpu = true;
    }
    if (!any_radio && !any_cpu) return 0;
    const char *sep = "";
    int members = 0;
    if (any_radio) {
        fprintf(out, "%s\n    \"radio_time_in_state\": {\n"
                "      \"unit\": \"ns\",\n"
                "      \"definition\": \"per node, nanoseconds in each radio state, summed "
                "from this run's radio events (events.ndjson type radio: off/on/tx/rx); "
                "the open state at the end is closed at simulation_time_ns; "
                "interfered is the receiver's time in frames it could not decode\",\n"
                "      \"value\": {", sep);
        const char *ns = "";
        for (int s = 0; s < JSON_EXPORT_MAX_NODES; s++) {
            if (svc->radio_state[s] < 0 || svc->node_id[s] <= 0) continue;
            fprintf(out, "%s\n        \"%d\": {", ns, svc->node_id[s]); ns = ",";
            for (int k = 0; k < 5; k++)
                fprintf(out, "%s\"%s\": %" PRId64, k ? ", " : " ", RADIO_NAMES[k],
                        svc->radio_ns[s][k]);
            fputs(" }", out);
        }
        fputs("\n      }\n    }", out);
        fprintf(out, ",\n    \"radio_duty_cycle\": {\n"
                "      \"unit\": \"ratio\",\n"
                "      \"definition\": \"per node, (on+tx+rx+interfered)/(off+on+tx+rx+interfered) "
                "from radio_time_in_state\",\n"
                "      \"value\": {");
        ns = "";
        for (int s = 0; s < JSON_EXPORT_MAX_NODES; s++) {
            if (svc->radio_state[s] < 0 || svc->node_id[s] <= 0) continue;
            int64_t on = 0, tot = 0;
            for (int k = 0; k < 5; k++) { tot += svc->radio_ns[s][k]; if (k) on += svc->radio_ns[s][k]; }
            fprintf(out, "%s\n        \"%d\": %.6f", ns, svc->node_id[s],
                    tot > 0 ? (double)on / (double)tot : 0.0); ns = ",";
        }
        fputs("\n      }\n    }", out);
        sep = ",";
        members += 2;
    }
    if (any_cpu) {
        fprintf(out, "%s\n    \"cpu_time_in_state\": {\n"
                "      \"unit\": \"ns\",\n"
                "      \"definition\": \"per node, nanoseconds in each CPU power mode, summed "
                "from this run's cpu transitions (written to events.ndjson as type cpu with "
                "--cpu-events); active = executing, lpm0..lpm4 = MSP430 low-power modes, "
                "sleep = Cortex-M WFI/WFE, pm1..pm3 = CC2538 deep sleep; the open mode at the end is closed at "
                "simulation_time_ns\",\n"
                "      \"value\": {", sep);
        const char *ns = "";
        for (int s = 0; s < JSON_EXPORT_MAX_NODES; s++) {
            if (svc->cpu_mode[s] < 0 || svc->node_id[s] <= 0) continue;
            fprintf(out, "%s\n        \"%d\": {", ns, svc->node_id[s]); ns = ",";
            const char *ks = " ";
            for (int k = 0; k < SIM_CPU_MODE_COUNT; k++) {
                if (svc->cpu_ns[s][k] == 0 && k != 0) continue;
                fprintf(out, "%s\"%s\": %" PRId64, ks, CPU_NAMES[k], svc->cpu_ns[s][k]);
                ks = ", ";
            }
            fputs(" }", out);
        }
        fputs("\n      },\n      \"inputs\": {\n"
              "        \"core_totals\": {", out);
        ns = "";
        for (int s = 0; s < JSON_EXPORT_MAX_NODES; s++) {
            if (!svc->have_cpu_totals[s] || svc->node_id[s] <= 0) continue;
            fprintf(out, "%s\n          \"%d\": { \"active\": %" PRId64 ", \"low_power\": %" PRId64 " }",
                    ns, svc->node_id[s], svc->cpu_total_active_ns[s],
                    svc->cpu_total_lpm_ns[s]); ns = ",";
        }
        fputs("\n        },\n        \"core_totals_definition\": \"the core's own cumulative "
              "active and low-power nanoseconds at the end of the run (lpm_ns accrued at "
              "each fast-forward), the cross-check for the sums above; they differ by the "
              "startup delay before the node booted and, on ARM cores, by the slice "
              "overshoot a wind-back at the horizon credits to low power (issue #76), "
              "0.1% on nRF52840 RPL\"\n      }\n    }", out);
        members += 1;
    }
    return members;
}

static int json_export_init(sim_runtime_t *sim, const void *cfg, void **state) {
    (void)sim;
    *state = (void *)cfg;
    return 0;
}

static void json_export_destroy(sim_runtime_t *sim, void *state) {
    (void)sim;
    json_export_close((json_export_service_t *)state);
}

const sim_service_ops_t json_export_service_ops = {
    .name     = "json-export",
    .init     = json_export_init,
    .destroy  = json_export_destroy,
    .on_event = json_export_on_event,
};
