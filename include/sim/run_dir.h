/*
 * run_dir — the evidence a run leaves behind (agent-sim protocol,
 * docs/design/agent-plan.md):
 *
 *   config.effective.yaml   the configuration that ran, written at start
 *   events.ndjson           the observer stream (json_export_service)
 *   scenario.replay.yaml    that configuration plus every action that fired
 *   result.json             verdict, termination reason, exit code — written
 *                           LAST, so its presence means the run is complete
 *
 * The module only records; it never influences the simulation.  Every exit
 * path of the runner — a bad flag included — ends in run_dir_finish(), so an
 * agent always finds a result.json that says why the run stopped.
 */
#ifndef SIM_RUN_DIR_H
#define SIM_RUN_DIR_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define RUN_DIR_PROTOCOL        "agent-sim/0.3"
#define RUN_DIR_MAX_ACTIONS     256
#define RUN_DIR_MAX_FIRMWARE    16
#define RUN_DIR_MAX_CONDITIONS  64

typedef struct {
    int64_t t_ns;
    int     node;            /* < 0 = no node */
    bool    applied;
    char    name[16];
    char    args[384];       /* YAML flow mapping, "" = none */
} run_dir_action_t;

typedef struct {
    char path[256];
    char sha256[65];
    char type[64];           /* mote-type name, "" = unnamed */
    int  node;               /* first node that runs it, < 0 = unknown */
} run_dir_firmware_t;

typedef struct {
    bool    invariant;       /* false = expect */
    bool    ok;
    int64_t t_ns;            /* < 0 = never decided by an event */
    int64_t seq;             /* < 0 = none */
    char    condition[640];  /* JSON object */
} run_dir_condition_t;

typedef struct run_dir {
    bool   active;
    char   dir[768];
    char   events_path[800];
    double wall_start_ms;

    /* Filled by the runner as the run proceeds. */
    int     seed;
    int     nodes;
    int64_t simulation_time_ns;
    bool    nondeterministic;        /* a wall-clock input was part of the run */
    bool    events_written;
    int64_t t_regressions;           /* events stamped before their node's
                                      * previous one (see json_export_service) */
    char   *replay_config;           /* malloc'd YAML of the effective config,
                                      * scheduled actions stripped */
    int                 action_count;
    run_dir_action_t    actions[RUN_DIR_MAX_ACTIONS];
    int                 firmware_count;
    run_dir_firmware_t  firmware[RUN_DIR_MAX_FIRMWARE];
    int                 condition_count;
    run_dir_condition_t conditions[RUN_DIR_MAX_CONDITIONS];
    char   message[512];             /* why a run never started, "" = n/a */
    /* The `metrics` object of result.json is written by whoever accumulated
     * them: each writer emits the members it owns (no braces) and returns how
     * many it wrote; run_dir_finish joins them.  None registered writes `{}`. */
    int     metrics_writer_count;
    int   (*write_metrics[4])(void *user, FILE *out, int64_t end_ns);
    void   *metrics_user[4];
} run_dir_t;

/* Create `dir` (parents included) and claim it.  A directory that already
 * holds a result.json is refused unless `overwrite`; with it, the previous
 * run's artifacts are removed first so stale evidence cannot survive.
 * Returns 0, or -1 with a diagnostic printed (the run must not start). */
int run_dir_begin(run_dir_t *rd, const char *dir, bool overwrite,
                  double wall_now_ms);

/* "<dir>/<name>" into a caller buffer. */
void run_dir_path(const run_dir_t *rd, const char *name, char *out, int cap);

/* Record a scenario action; returns its action_seq (or -1 when full). */
int run_dir_record_action(run_dir_t *rd, int64_t t_ns, const char *name,
                          int node, bool applied, const char *args);

/* Record a firmware image once per distinct path (hashes the file). */
void run_dir_add_firmware(run_dir_t *rd, const char *path, const char *type,
                          int node);

run_dir_condition_t *run_dir_add_condition(run_dir_t *rd);

/* Write scenario.replay.yaml, then result.json.  `exit_code` is the process
 * exit code the runner is about to return; termination_reason and verdict are
 * derived from it (the mapping is total).  Returns 0 on success. */
int run_dir_finish(run_dir_t *rd, int exit_code, double wall_now_ms);

/* JSON string body escaping shared with the exporter. */
void run_dir_json_string(char *out, int cap, const char *s);

/* Register a result.json metrics writer (at most four). */
static inline void run_dir_add_metrics_writer(run_dir_t *rd,
        int (*fn)(void *, FILE *, int64_t), void *user) {
    if (rd->metrics_writer_count < 4) {
        rd->write_metrics[rd->metrics_writer_count] = fn;
        rd->metrics_user[rd->metrics_writer_count] = user;
        rd->metrics_writer_count++;
    }
}

#endif /* SIM_RUN_DIR_H */
