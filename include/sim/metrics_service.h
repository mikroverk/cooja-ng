/*
 * metrics_service — log-convention metrics for a run directory's result.json
 * (agent-sim M4): the application sequence metric (received, lost, max_seq,
 * last_gap_seq, pdr) and end-to-end latency, both defined over console lines
 * with the regexes the scenario's test.metrics gives, the way the upstream
 * Contiki-NG Cooja scripts count "Data received" lines.
 *
 * Consumes SIM_OBS_MOTE_LOG_LINE through the host fan-out; changes no run.
 * The runner starts it with the scenario's metric list and installs
 * metrics_service_write() as a result.json metrics writer.
 */
#ifndef SIM_METRICS_SERVICE_H
#define SIM_METRICS_SERVICE_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "sim_service.h"
#include "sim_config.h"

#define METRICS_MAX_NODES    128
#define METRICS_MAX_SOURCES  16      /* distinct senders a receiver sees, per metric */
#define METRICS_MAX_IDENTITY 4       /* identity captures kept per node */
#define METRICS_PENDING      256     /* unmatched sends kept per sender, per metric */
#define METRICS_MAX_PAIRS    64      /* (receiver, sender) pairs per metric */
#define METRICS_SAMPLES      4096    /* latency samples kept per pair */

typedef struct {
    char    key[64];        /* source string as printed, or "" for a receiver with no source group */
    int     src_node;       /* node the key was resolved to, -1 = unresolved */
    int64_t received, lost, reordered;
    int64_t first_seq, last_seq, max_seq, last_gap_seq;   /* -1 = none */
} metrics_seq_t;

typedef struct {
    int     recv_node, send_node;
    int64_t matched, sent_seen;
    int     n;
    int64_t *samples;       /* METRICS_SAMPLES, malloc'd */
} metrics_pair_t;

typedef struct {
    int64_t seq[METRICS_PENDING], t[METRICS_PENDING];
    int     head, count;    /* ring */
    int64_t sent;
} metrics_sends_t;

typedef struct {
    const sim_test_metric_t *cfg;
    void   *recv_re, *send_re, *ident_re;     /* regex_t*, heap */
    bool    ok;             /* regexes compiled */
    /* sequence: per receiver slot, per source */
    int           seq_count[METRICS_MAX_NODES];
    metrics_seq_t seq[METRICS_MAX_NODES][METRICS_MAX_SOURCES];
    /* latency */
    metrics_sends_t *sends;                   /* [METRICS_MAX_NODES], malloc'd when used */
    int             pair_count;
    metrics_pair_t  pairs[METRICS_MAX_PAIRS];
    int64_t unmatched_receives, ambiguous_receives;
} metrics_metric_t;

typedef struct metrics_service {
    int  count;
    metrics_metric_t m[MAX_TEST_METRICS];
    /* slot -> Cooja node id, and the identity strings each node printed */
    int  node_id[METRICS_MAX_NODES];
    int  ident_count[METRICS_MAX_NODES];
    char ident[METRICS_MAX_NODES][METRICS_MAX_IDENTITY][64];
    bool active;
    int64_t now_ns;         /* stamp of the line being processed */
    char error[256];        /* a regex that did not compile */
} metrics_service_t;

/* Compile the metrics' regexes; returns 0, or -1 with svc->error set (the
 * run is then refused as a configuration error).  cfg == NULL or no metrics
 * leaves the service inert. */
int  metrics_service_start(metrics_service_t *svc, const sim_test_config_t *cfg);
void metrics_service_stop(metrics_service_t *svc);
/* result.json metrics writer (run_dir_t.write_metrics signature): the members
 * of the metrics object, no braces; returns the number of members written. */
int  metrics_service_write(void *svc, FILE *out, int64_t end_ns);

extern const sim_service_ops_t metrics_service_ops;
#endif /* SIM_METRICS_SERVICE_H */
