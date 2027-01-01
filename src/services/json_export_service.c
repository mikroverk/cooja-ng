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
       OBS_MOTE_REMOVED, OBS_INTERFERENCE };

int json_export_open(json_export_service_t *svc, const char *path) {
    memset(svc, 0, sizeof(*svc));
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
        static const char *const names[] = { "off", "on", "tx", "rx" };
        int st = ev->u.radio_state.state;
        if (st < 0 || st > 3) break;   /* INTF is reported as `interference` */
        event_open(svc, "radio", ev->time_ns, slot, node_id_of(svc, sim, slot),
                   OBS_RADIO);
        fprintf(svc->f, ",\"state\":\"%s\"}\n", names[st]);
        break;
    }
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
