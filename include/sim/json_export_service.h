/*
 * json_export_service — serializes the kernel observer stream to a run
 * directory's events.ndjson (agent-sim protocol, docs/design/agent-plan.md).
 *
 * One JSON object per line; every event carries `type`, `t` (integer
 * nanoseconds of simulated time), `node` (the Cooja node id, never the slot
 * index) and a strictly increasing `seq`.  The service only reads the observer
 * stream, so attaching it cannot change a run.
 */
#ifndef SIM_JSON_EXPORT_SERVICE_H
#define SIM_JSON_EXPORT_SERVICE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "sim_service.h"

#define JSON_EXPORT_MAX_NODES 128   /* the runner's MAX_NODES */
#define JSON_EXPORT_MAX_LEDS  3     /* SIM_MAX_LEDS */

typedef struct json_export_service {
    FILE       *f;
    const char *path;
    int64_t     next_seq;
    int64_t     max_t;           /* latest stamp written */
    int64_t     t_regressions;   /* events stamped earlier than the node's
                                  * previous event (tx/rx are emitted at frame
                                  * completion with their accurate start) */
    int64_t     last_t[JSON_EXPORT_MAX_NODES];
    int         node_id[JSON_EXPORT_MAX_NODES];  /* slot -> Cooja node id, 0 = unknown */
    uint8_t     leds[JSON_EXPORT_MAX_NODES][JSON_EXPORT_MAX_LEDS];
    bool        seen[32];        /* which observation types were written */

    /* Time in state (agent-sim M4): per slot, the open dwell and the sums,
     * accumulated from the same transitions the file carries.  Radio states
     * index sim_radio_state_t (0..4), CPU modes SIM_CPU_MODE_* (0..6). */
    bool        cpu_events;      /* --cpu-events: write `cpu` lines (the sums
                                  * are kept either way) */
    int8_t      radio_state[JSON_EXPORT_MAX_NODES];   /* -1 = none yet */
    int64_t     radio_since[JSON_EXPORT_MAX_NODES];
    int64_t     radio_ns[JSON_EXPORT_MAX_NODES][5];
    int8_t      cpu_mode[JSON_EXPORT_MAX_NODES];      /* -1 = none yet */
    int64_t     cpu_since[JSON_EXPORT_MAX_NODES];
    int64_t     cpu_ns[JSON_EXPORT_MAX_NODES][10];   /* SIM_CPU_MODE_COUNT */
    bool        have_cpu_totals[JSON_EXPORT_MAX_NODES];
    int64_t     cpu_total_active_ns[JSON_EXPORT_MAX_NODES]; /* SIM_OBS_CPU_STATE */
    int64_t     cpu_total_lpm_ns[JSON_EXPORT_MAX_NODES];
    int64_t     end_ns;          /* SIM_OBS_SIM_STOP, or the last stamp */
} json_export_service_t;

/* Open `path` for writing.  Returns 0 on success, -1 on failure (the service
 * then stays inert). */
int  json_export_open(json_export_service_t *svc, const char *path);
bool json_export_is_open(const json_export_service_t *svc);

/* seq of the most recently written event, or -1 before the first one.  A
 * condition that is satisfied by the event being delivered reads this right
 * after the exporter (attached first) has written it. */
int64_t json_export_last_seq(const json_export_service_t *svc);

/* Record an applied scenario action.  `node` < 0 omits the field; `args` is
 * a JSON object ("" = none), the same text scenario.replay.yaml carries. */
void json_export_action(json_export_service_t *svc, int64_t t_ns, int node,
                        const char *name, int action_seq, const char *args);

/* Flush and close.  Safe to call twice. */
void json_export_close(json_export_service_t *svc);

/* Write the `metrics` object of result.json (the value of the key, not the
 * key): time in state per node from the transition stream, closed at
 * `end_ns`, with the duty cycle derived from it and the end-of-run CPU totals
 * as the cross-check.  run_dir_finish() calls it through run_dir_t.write_metrics. */
void json_export_write_metrics(void *svc, FILE *out, int64_t end_ns);

/* Append `s` to `out` as the body of a JSON string (no quotes): escapes
 * control bytes, and bytes >= 0x80 as \u00XX so the file is valid UTF-8
 * whatever a guest prints. */
void json_export_write_escaped(FILE *out, const char *s, int len);

extern const sim_service_ops_t json_export_service_ops;

#endif /* SIM_JSON_EXPORT_SERVICE_H */
