/*
 * metrics_service — see include/sim/metrics_service.h.
 */
#include "metrics_service.h"
#include "sim_observer.h"
#include "sim_runtime.h"

#include <inttypes.h>
#include <regex.h>
#include <stdlib.h>
#include <string.h>

/* Contiki-NG prints "Tentative link-local IPv6 address: fe80::212:7402:2:202"
 * at boot; the interface identifier after fe80:: is what every address of
 * that node ends with, global ones included. */
#define DEFAULT_IDENTITY "link-local IPv6 address: fe80::([0-9a-f:]+)"

static int compile(void **out, const char *pattern, char *err, size_t errlen) {
    regex_t *re = malloc(sizeof(*re));
    if (!re) return -1;
    int rc = regcomp(re, pattern, REG_EXTENDED);
    if (rc != 0) {
        char msg[128];
        regerror(rc, re, msg, sizeof(msg));
        snprintf(err, errlen, "bad regex \"%s\": %s", pattern, msg);
        free(re);
        return -1;
    }
    *out = re;
    return 0;
}

static void release(void **re) {
    if (*re) { regfree((regex_t *)*re); free(*re); *re = NULL; }
}

int metrics_service_start(metrics_service_t *svc, const sim_test_config_t *cfg) {
    memset(svc, 0, sizeof(*svc));
    for (int s = 0; s < METRICS_MAX_NODES; s++) svc->node_id[s] = 0;
    if (!cfg || cfg->metric_count <= 0) return 0;
    svc->count = cfg->metric_count;
    for (int i = 0; i < svc->count; i++) {
        metrics_metric_t *m = &svc->m[i];
        m->cfg = &cfg->metrics[i];
        if (compile(&m->recv_re, m->cfg->pattern, svc->error, sizeof(svc->error)) != 0)
            return -1;
        if (m->cfg->send_pattern[0] &&
            compile(&m->send_re, m->cfg->send_pattern, svc->error, sizeof(svc->error)) != 0)
            return -1;
        const char *ident = m->cfg->identity[0] ? m->cfg->identity : DEFAULT_IDENTITY;
        if (compile(&m->ident_re, ident, svc->error, sizeof(svc->error)) != 0)
            return -1;
        for (int s = 0; s < METRICS_MAX_NODES; s++) m->seq_count[s] = 0;
        if (strcmp(m->cfg->kind, "latency") == 0) {
            m->sends = calloc(METRICS_MAX_NODES, sizeof(metrics_sends_t));
            if (!m->sends) { snprintf(svc->error, sizeof(svc->error), "out of memory"); return -1; }
        }
        m->ok = true;
    }
    svc->active = true;
    return 0;
}

void metrics_service_stop(metrics_service_t *svc) {
    for (int i = 0; i < svc->count; i++) {
        metrics_metric_t *m = &svc->m[i];
        release(&m->recv_re); release(&m->send_re); release(&m->ident_re);
        free(m->sends); m->sends = NULL;
        for (int p = 0; p < m->pair_count; p++) { free(m->pairs[p].samples); m->pairs[p].samples = NULL; }
    }
    svc->active = false;
}

/* --- matching ------------------------------------------------------------ */

static bool match_group(regex_t *re, const char *line, int group, char *out, size_t cap,
                        int64_t *as_int) {
    regmatch_t mm[4];
    if (regexec(re, line, 4, mm, 0) != 0) return false;
    if (group > 3 || mm[group].rm_so < 0) { if (out) out[0] = '\0'; return group == 0 || false; }
    size_t n = (size_t)(mm[group].rm_eo - mm[group].rm_so);
    if (out) {
        if (n >= cap) n = cap - 1;
        memcpy(out, line + mm[group].rm_so, n); out[n] = '\0';
    }
    if (as_int) *as_int = strtoll(line + mm[group].rm_so, NULL, 10);
    return true;
}

/* A line of node `slot` matched the identity regex: remember the capture. */
static void note_identity(metrics_service_t *svc, int slot, const char *id) {
    if (!id[0]) return;
    for (int k = 0; k < svc->ident_count[slot]; k++)
        if (strcmp(svc->ident[slot][k], id) == 0) return;
    if (svc->ident_count[slot] < METRICS_MAX_IDENTITY)
        snprintf(svc->ident[slot][svc->ident_count[slot]++], 64, "%s", id);
}

/* Which slot does a printed source string name?  The one with an identity
 * capture the string ends with.  -1 if none or more than one. */
static int resolve_source(const metrics_service_t *svc, const char *src) {
    int found = -1;
    size_t sl = strlen(src);
    for (int s = 0; s < METRICS_MAX_NODES; s++) {
        for (int k = 0; k < svc->ident_count[s]; k++) {
            size_t il = strlen(svc->ident[s][k]);
            if (il > 0 && il <= sl && strcmp(src + sl - il, svc->ident[s][k]) == 0) {
                if (found >= 0 && found != s) return -1;
                found = s;
            }
        }
    }
    return found;
}

static metrics_seq_t *seq_for(metrics_metric_t *m, int slot, const char *key) {
    for (int k = 0; k < m->seq_count[slot]; k++)
        if (strcmp(m->seq[slot][k].key, key) == 0) return &m->seq[slot][k];
    if (m->seq_count[slot] >= METRICS_MAX_SOURCES) return NULL;
    metrics_seq_t *q = &m->seq[slot][m->seq_count[slot]++];
    memset(q, 0, sizeof(*q));
    snprintf(q->key, sizeof(q->key), "%s", key);
    q->src_node = -1;
    q->first_seq = q->last_seq = q->max_seq = q->last_gap_seq = -1;
    return q;
}

/* The upstream Cooja scripts' counting: a number that is not last+1 is a
 * gap of (num - last - 1) lost messages and sets last_gap_seq = num; a number
 * at or below the last is a reordered/duplicate delivery and counts no gap. */
static void seq_update(metrics_seq_t *q, int64_t num) {
    q->received++;
    if (q->first_seq < 0) { q->first_seq = num; q->last_seq = num; q->max_seq = num; return; }
    if (num > q->last_seq + 1) {
        q->lost += num - q->last_seq - 1;
        q->last_gap_seq = num;
    } else if (num <= q->last_seq) {
        q->reordered++;
    }
    if (num > q->last_seq) q->last_seq = num;
    if (num > q->max_seq) q->max_seq = num;
}

static metrics_pair_t *pair_for(metrics_metric_t *m, int recv_slot, int send_slot) {
    for (int p = 0; p < m->pair_count; p++)
        if (m->pairs[p].recv_node == recv_slot && m->pairs[p].send_node == send_slot)
            return &m->pairs[p];
    if (m->pair_count >= METRICS_MAX_PAIRS) return NULL;
    metrics_pair_t *p = &m->pairs[m->pair_count++];
    memset(p, 0, sizeof(*p));
    p->recv_node = recv_slot; p->send_node = send_slot;
    p->samples = malloc(METRICS_SAMPLES * sizeof(int64_t));
    return p;
}

/* Take the most recent unmatched send of `seq` from `slot`; its time or -1. */
static int64_t take_send(metrics_sends_t *s, int64_t seq) {
    for (int i = 0; i < s->count; i++) {
        int idx = (s->head - 1 - i + METRICS_PENDING) % METRICS_PENDING;
        if (s->seq[idx] == seq) {
            int64_t t = s->t[idx];
            s->seq[idx] = -1;        /* consumed */
            return t;
        }
    }
    return -1;
}

static void on_log(metrics_service_t *svc, int slot, int node_id, const char *line) {
    if (slot < 0 || slot >= METRICS_MAX_NODES) return;
    svc->node_id[slot] = node_id;
    char buf[64];
    for (int i = 0; i < svc->count; i++) {
        metrics_metric_t *m = &svc->m[i];
        if (!m->ok) continue;
        if (match_group((regex_t *)m->ident_re, line, 1, buf, sizeof(buf), NULL))
            note_identity(svc, slot, buf);
        /* a send line (latency) */
        if (m->send_re && (m->cfg->send_node < 0 || m->cfg->send_node == node_id)) {
            int64_t seq;
            if (match_group((regex_t *)m->send_re, line, 1, NULL, 0, &seq)) {
                metrics_sends_t *s = &m->sends[slot];
                s->seq[s->head] = seq; s->t[s->head] = svc->now_ns;
                s->head = (s->head + 1) % METRICS_PENDING;
                if (s->count < METRICS_PENDING) s->count++;
                s->sent++;
            }
        }
        /* a receive line */
        if (m->cfg->node >= 0 && m->cfg->node != node_id) continue;
        int64_t seq;
        char src[64] = "";
        if (!match_group((regex_t *)m->recv_re, line, 1, NULL, 0, &seq)) continue;
        match_group((regex_t *)m->recv_re, line, 2, src, sizeof(src), NULL);
        int src_slot = src[0] ? resolve_source(svc, src) : -1;
        if (strcmp(m->cfg->kind, "sequence") == 0) {
            metrics_seq_t *q = seq_for(m, slot, src);
            if (!q) continue;
            if (src_slot >= 0) q->src_node = src_slot;
            seq_update(q, seq);
        } else {
            /* latency: pair with the sender's unmatched send of this seq */
            int sender = src_slot;
            if (sender < 0) {
                int cands = 0;
                for (int s = 0; s < METRICS_MAX_NODES; s++) {
                    metrics_sends_t *sd = &m->sends[s];
                    for (int k = 0; k < sd->count; k++)
                        if (sd->seq[k] == seq) { if (sender != s) { cands++; sender = s; } break; }
                }
                if (cands > 1) { m->ambiguous_receives++; continue; }
            }
            if (sender < 0) { m->unmatched_receives++; continue; }
            int64_t t_send = take_send(&m->sends[sender], seq);
            if (t_send < 0) { m->unmatched_receives++; continue; }
            metrics_pair_t *p = pair_for(m, slot, sender);
            if (!p || !p->samples) continue;
            if (p->n < METRICS_SAMPLES) p->samples[p->n++] = svc->now_ns - t_send;
            p->matched++;
        }
    }
}

static void metrics_on_event(sim_runtime_t *sim, void *state, const sim_observer_event_t *ev) {
    (void)sim;
    metrics_service_t *svc = (metrics_service_t *)state;
    if (!svc || !svc->active || ev->kind != SIM_OBS_MOTE_LOG_LINE) return;
    /* the line is not NUL-terminated at len necessarily; copy */
    char line[512];
    int n = ev->u.log_line.len < (int)sizeof(line) - 1 ? ev->u.log_line.len : (int)sizeof(line) - 1;
    memcpy(line, ev->u.log_line.line, (size_t)n); line[n] = '\0';
    svc->now_ns = ev->time_ns;
    on_log(svc, ev->mote_index, ev->u.log_line.node_id, line);
}

/* --- result.json --------------------------------------------------------- */

static int cmp64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}

static void write_json_string(FILE *out, const char *s) {
    fputc('"', out);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { fputc('\\', out); fputc(c, out); }
        else if (c < 0x20) fprintf(out, "\\u%04x", c);
        else fputc(c, out);
    }
    fputc('"', out);
}

static void node_key(const metrics_service_t *svc, int slot, char *out, size_t cap) {
    snprintf(out, cap, "%d", svc->node_id[slot] > 0 ? svc->node_id[slot] : slot);
}

int metrics_service_write(void *state, FILE *out, int64_t end_ns) {
    (void)end_ns;
    metrics_service_t *svc = (metrics_service_t *)state;
    if (!svc || !svc->active) return 0;
    int members = 0;
    char nk[16], sk[16];
    for (int i = 0; i < svc->count; i++) {
        metrics_metric_t *m = &svc->m[i];
        if (!m->ok) continue;
        if (members) fputs(",", out);
        members++;
        fputs("\n    ", out); write_json_string(out, m->cfg->name); fputs(": {\n", out);
        if (strcmp(m->cfg->kind, "sequence") == 0) {
            fputs("      \"unit\": \"count\",\n      \"definition\": \"per receiving node and source: "
                  "received = lines matching the pattern; the capture is a sequence number; a number "
                  "above the last seen plus one adds the gap to lost and sets last_gap_seq, a number "
                  "at or below the last seen counts as reordered; pdr = received/(received+lost), so "
                  "losses after the last delivery are invisible, as in the upstream Cooja scripts; "
                  "a source is the second capture, keyed by the node it resolves to\",\n", out);
            fputs("      \"pattern\": ", out); write_json_string(out, m->cfg->pattern);
            fputs(",\n      \"value\": {", out);
            const char *ns = "";
            for (int s = 0; s < METRICS_MAX_NODES; s++) {
                if (m->seq_count[s] == 0) continue;
                node_key(svc, s, nk, sizeof(nk));
                fprintf(out, "%s\n        \"%s\": {", ns, nk); ns = ",";
                const char *ss = "";
                for (int k = 0; k < m->seq_count[s]; k++) {
                    const metrics_seq_t *q = &m->seq[s][k];
                    double pdr = (q->received + q->lost) > 0
                               ? (double)q->received / (double)(q->received + q->lost) : 0.0;
                    fputs(ss, out); ss = ",";
                    fputs("\n          ", out);
                    if (q->src_node >= 0) { node_key(svc, q->src_node, sk, sizeof(sk)); write_json_string(out, sk); }
                    else write_json_string(out, q->key[0] ? q->key : "all");
                    fprintf(out, ": { \"received\": %" PRId64 ", \"lost\": %" PRId64 ", \"reordered\": %" PRId64
                            ", \"first_seq\": %" PRId64 ", \"max_seq\": %" PRId64 ", \"last_gap_seq\": %" PRId64
                            ", \"pdr\": %.6f", q->received, q->lost, q->reordered, q->first_seq, q->max_seq,
                            q->last_gap_seq, pdr);
                    if (q->src_node < 0 && q->key[0]) { fputs(", \"source\": ", out); write_json_string(out, q->key); }
                    fputs(" }", out);
                }
                fputs("\n        }", out);
            }
            fputs("\n      }\n    }", out);
        } else {
            fputs("      \"unit\": \"ns\",\n      \"definition\": \"per receiving node and sending node: "
                  "a receive line's sequence number is paired with the sender's most recent unmatched "
                  "send line with the same number, the sender being the node the receive line's "
                  "second capture resolves to (or the only node with such a send pending); latency = "
                  "receive line time minus send line time, both console line completion times; "
                  "sent = send lines seen from that sender, pdr = matched/sent; unmatched_receives "
                  "had no pending send, ambiguous_receives more than one candidate sender\",\n", out);
            fputs("      \"pattern\": ", out); write_json_string(out, m->cfg->pattern);
            fputs(",\n      \"send_pattern\": ", out); write_json_string(out, m->cfg->send_pattern);
            fprintf(out, ",\n      \"unmatched_receives\": %" PRId64 ",\n      \"ambiguous_receives\": %" PRId64,
                    m->unmatched_receives, m->ambiguous_receives);
            fputs(",\n      \"value\": {", out);
            /* group pairs by receiver */
            const char *ns = "";
            for (int r = 0; r < METRICS_MAX_NODES; r++) {
                bool any = false;
                for (int p = 0; p < m->pair_count; p++) if (m->pairs[p].recv_node == r) any = true;
                if (!any) continue;
                node_key(svc, r, nk, sizeof(nk));
                fprintf(out, "%s\n        \"%s\": {", ns, nk); ns = ",";
                const char *ss = "";
                for (int p = 0; p < m->pair_count; p++) {
                    metrics_pair_t *pr = &m->pairs[p];
                    if (pr->recv_node != r) continue;
                    node_key(svc, pr->send_node, sk, sizeof(sk));
                    int64_t sent = m->sends ? m->sends[pr->send_node].sent : 0;
                    double pdr = sent > 0 ? (double)pr->matched / (double)sent : 0.0;
                    fprintf(out, "%s\n          \"%s\": { \"matched\": %" PRId64 ", \"sent\": %" PRId64 ", \"pdr\": %.6f",
                            ss, sk, pr->matched, sent, pdr); ss = ",";
                    if (pr->n > 0) {
                        qsort(pr->samples, (size_t)pr->n, sizeof(int64_t), cmp64);
                        long double sum = 0; for (int k = 0; k < pr->n; k++) sum += pr->samples[k];
                        int i50 = (pr->n - 1) * 50 / 100, i95 = (pr->n - 1) * 95 / 100;
                        fprintf(out, ", \"min\": %" PRId64 ", \"p50\": %" PRId64 ", \"p95\": %" PRId64
                                ", \"max\": %" PRId64 ", \"mean\": %" PRId64 ", \"samples\": %d",
                                pr->samples[0], pr->samples[i50], pr->samples[i95], pr->samples[pr->n - 1],
                                (int64_t)(sum / pr->n), pr->n);
                    }
                    fputs(" }", out);
                }
                fputs("\n        }", out);
            }
            fputs("\n      }\n    }", out);
        }
    }
    return members;
}

static int metrics_init(sim_runtime_t *sim, const void *cfg, void **state) {
    (void)sim; *state = (void *)cfg; return 0;
}
static void metrics_destroy(sim_runtime_t *sim, void *state) {
    (void)sim; (void)state;   /* the owner stops it after result.json is written */
}

const sim_service_ops_t metrics_service_ops = {
    .name     = "metrics",
    .init     = metrics_init,
    .destroy  = metrics_destroy,
    .on_event = metrics_on_event,
};
