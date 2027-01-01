/*
 * Implementation of the run directory — see include/sim/run_dir.h.
 */
#include "run_dir.h"
#include "capabilities.h"
#include "csim_version.h"
#include "sha256.h"
#include "shell_service.h"   /* SHELL_EXIT_* — the shared exit-code table */

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The artifacts a run directory may hold; --overwrite removes exactly these. */
static const char *const k_artifacts[] = {
    "result.json", "events.ndjson", "scenario.replay.yaml",
    "config.effective.yaml", "capabilities.json", NULL
};

void run_dir_path(const run_dir_t *rd, const char *name, char *out, int cap) {
    snprintf(out, (size_t)cap, "%s/%s", rd->dir, name);
}

static int mkdir_p(const char *dir) {
    char tmp[768];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
    return 0;
}

int run_dir_begin(run_dir_t *rd, const char *dir, bool overwrite,
                  double wall_now_ms) {
    memset(rd, 0, sizeof(*rd));
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/') n--;
    if (n == 0 || n >= sizeof(rd->dir)) {
        fprintf(stderr, "--run-dir: bad directory '%s'\n", dir);
        return -1;
    }
    memcpy(rd->dir, dir, n);
    rd->dir[n] = '\0';
    if (mkdir_p(rd->dir) != 0) {
        fprintf(stderr, "--run-dir: cannot create %s: %s\n", rd->dir,
                strerror(errno));
        return -1;
    }
    char path[1024];
    run_dir_path(rd, "result.json", path, sizeof(path));
    if (access(path, F_OK) == 0 && !overwrite) {
        fprintf(stderr, "--run-dir: %s already holds a finished run "
                "(result.json); use a fresh directory or --overwrite\n",
                rd->dir);
        return -1;
    }
    for (int i = 0; k_artifacts[i]; i++) {
        run_dir_path(rd, k_artifacts[i], path, sizeof(path));
        if (unlink(path) != 0 && errno != ENOENT) {
            fprintf(stderr, "--run-dir: cannot remove stale %s: %s\n", path,
                    strerror(errno));
            return -1;
        }
    }
    run_dir_path(rd, "events.ndjson", rd->events_path, sizeof(rd->events_path));
    rd->wall_start_ms = wall_now_ms;
    rd->active = true;
    return 0;
}

int run_dir_record_action(run_dir_t *rd, int64_t t_ns, const char *name,
                          int node, bool applied, const char *args) {
    if (!rd->active || rd->action_count >= RUN_DIR_MAX_ACTIONS) return -1;
    run_dir_action_t *a = &rd->actions[rd->action_count];
    a->t_ns = t_ns;
    a->node = node;
    a->applied = applied;
    snprintf(a->name, sizeof(a->name), "%s", name);
    snprintf(a->args, sizeof(a->args), "%s", args ? args : "");
    return rd->action_count++;
}

void run_dir_add_firmware(run_dir_t *rd, const char *path, const char *type,
                          int node) {
    if (!rd->active || !path || !*path) return;
    for (int i = 0; i < rd->firmware_count; i++)
        if (strcmp(rd->firmware[i].path, path) == 0) return;
    if (rd->firmware_count >= RUN_DIR_MAX_FIRMWARE) return;
    run_dir_firmware_t *f = &rd->firmware[rd->firmware_count];
    snprintf(f->path, sizeof(f->path), "%s", path);
    snprintf(f->type, sizeof(f->type), "%s", type ? type : "");
    f->node = node;
    if (sha256_file_hex(path, f->sha256) != 0) return;   /* unreadable: the
                                       * loader reports it; no hash to record */
    rd->firmware_count++;
}

run_dir_condition_t *run_dir_add_condition(run_dir_t *rd) {
    if (!rd->active || rd->condition_count >= RUN_DIR_MAX_CONDITIONS)
        return NULL;
    run_dir_condition_t *c = &rd->conditions[rd->condition_count++];
    memset(c, 0, sizeof(*c));
    c->t_ns = -1;
    c->seq = -1;
    return c;
}

void run_dir_json_string(char *out, int cap, const char *s) {
    int o = 0;
    for (; *s && o + 7 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (c == '\t') { out[o++] = '\\'; out[o++] = 't'; }
        else if (c < 0x20 || c >= 0x7f)
            o += snprintf(out + o, (size_t)(cap - o), "\\u%04x", c);
        else out[o++] = (char)c;
    }
    out[o] = '\0';
}

/* The shared outcome table (SPEC "Exit codes"): every exit code the runner
 * can return maps to exactly one termination reason, verdict and — for a run
 * that did not pass — error code. */
static void outcome_of(int exit_code, const char **reason, const char **verdict,
                       const char **error, int *reported) {
    *reported = exit_code;
    switch (exit_code) {
    case SHELL_EXIT_PASS:      *reason = "completed";           *verdict = "pass";
                               *error = NULL; break;
    case SHELL_EXIT_ASSERT:    *reason = "assertion_failed";    *verdict = "fail";
                               *error = "assertion_failed"; break;
    case SHELL_EXIT_INVALID:   *reason = "configuration_error"; *verdict = "inconclusive";
                               *error = "configuration_error"; break;
    case SHELL_EXIT_GUEST:     *reason = "guest_failure";       *verdict = "fail";
                               *error = "guest_failure"; break;
    case SHELL_EXIT_WALL_TIME: *reason = "timeout_wall";        *verdict = "inconclusive";
                               *error = "timeout"; break;
    case SHELL_EXIT_CANCELLED: *reason = "cancelled";           *verdict = "inconclusive";
                               *error = "cancelled"; break;
    default:                   *reason = "simulator_error";     *verdict = "inconclusive";
                               *error = "internal_error"; *reported = 4; break;
    }
}

/* build/csim_commit.c, generated by the Makefile; "" outside a git tree. */
extern const char csim_commit[];
static const char *commit_string(void) { return csim_commit; }

/* What the build that produced this run could do: lets a reader check the
 * run's events and conditions against what was advertised. */
static int write_capabilities(const run_dir_t *rd) {
    char path[1024];
    run_dir_path(rd, "capabilities.json", path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    csim_print_capabilities(f);
    return fclose(f) == 0 ? 0 : -1;
}

static int write_replay(const run_dir_t *rd) {
    char path[1024];
    run_dir_path(rd, "scenario.replay.yaml", path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fprintf(f, "# written by cooja-ng %s at the end of the run: the effective "
               "configuration plus every action that was scheduled or fired\n",
            CSIM_VERSION);
    fprintf(f, "protocol: %s\nsimulator: cooja-ng\nversion: %s\n",
            RUN_DIR_PROTOCOL, CSIM_VERSION);
    if (*commit_string()) fprintf(f, "commit: %s\n", commit_string());
    fprintf(f, "seed: %d\n", rd->seed);
    if (rd->firmware_count) {
        fputs("firmware:\n", f);
        for (int i = 0; i < rd->firmware_count; i++)
            fprintf(f, "  - { path: \"%s\", sha256: %s }\n",
                    rd->firmware[i].path, rd->firmware[i].sha256);
    } else {
        fputs("firmware: []\n", f);
    }
    fputs("config:\n", f);
    const char *p = rd->replay_config ? rd->replay_config : "";
    if (!*p) fputs("  {}\n", f);
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0) { fputs("  ", f); fwrite(p, 1, len, f); }
        fputc('\n', f);
        p += len + (nl ? 1 : 0);
    }
    if (rd->action_count == 0) {
        fputs("actions: []\n", f);
    } else {
        fputs("actions:\n", f);
        for (int i = 0; i < rd->action_count; i++) {
            const run_dir_action_t *a = &rd->actions[i];
            fprintf(f, "  - { action_seq: %d, t: %" PRId64 ", name: %s, applied: %s",
                    i, a->t_ns, a->name, a->applied ? "true" : "false");
            if (a->node >= 0) fprintf(f, ", node: %d", a->node);
            if (a->args[0])   fprintf(f, ", args: %s", a->args);
            fputs(" }\n", f);
        }
    }
    return fclose(f) == 0 ? 0 : -1;
}

int run_dir_finish(run_dir_t *rd, int exit_code, double wall_now_ms) {
    if (!rd->active) return 0;
    rd->active = false;
    const char *reason, *verdict, *error;
    int reported;
    outcome_of(exit_code, &reason, &verdict, &error, &reported);
    /* A run that never started has no events and nothing to replay. */
    bool started = rd->replay_config != NULL;
    int rc = started ? write_replay(rd) : 0;
    if (!started && rd->events_written) {
        unlink(rd->events_path);   /* at most the mote_added lines of a setup
                                    * that was then refused */
        rd->events_written = false;
    }

    /* result.json goes through a temporary name: a reader that sees the file
     * sees all of it. */
    char path[1024], tmp[1040];
    run_dir_path(rd, "result.json", path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        fprintf(stderr, "--run-dir: cannot write %s: %s\n", tmp, strerror(errno));
        return -1;
    }
    char esc[1600];
    fprintf(f, "{\n  \"protocol\": \"%s\",\n  \"simulator\": \"cooja-ng\",\n"
               "  \"version\": \"%s\",\n", RUN_DIR_PROTOCOL, CSIM_VERSION);
    if (*commit_string()) fprintf(f, "  \"commit\": \"%s\",\n", commit_string());
    run_dir_json_string(esc, sizeof(esc), rd->dir);
    fprintf(f, "  \"run_dir\": \"%s\",\n", esc);
    fprintf(f, "  \"verdict\": \"%s\",\n  \"termination_reason\": \"%s\",\n"
               "  \"exit_code\": %d,\n", verdict, reason, reported);
    if (error) fprintf(f, "  \"error\": \"%s\",\n", error);
    if (rd->message[0]) {
        run_dir_json_string(esc, sizeof(esc), rd->message);
        fprintf(f, "  \"message\": \"%s\",\n", esc);
    }
    fprintf(f, "  \"seed\": %d,\n  \"deterministic\": %s,\n"
               "  \"simulation_time_ns\": %" PRId64 ",\n  \"wall_ms\": %.1f,\n",
            rd->seed, rd->nondeterministic ? "false" : "true",
            rd->simulation_time_ns, wall_now_ms - rd->wall_start_ms);
    if (rd->nodes > 0) fprintf(f, "  \"nodes\": %d,\n", rd->nodes);
    fputs("  \"firmware\": [", f);
    for (int i = 0; i < rd->firmware_count; i++) {
        const run_dir_firmware_t *fw = &rd->firmware[i];
        run_dir_json_string(esc, sizeof(esc), fw->path);
        fprintf(f, "%s\n    { \"path\": \"%s\", \"sha256\": \"%s\"",
                i ? "," : "", esc, fw->sha256);
        if (fw->type[0]) {
            run_dir_json_string(esc, sizeof(esc), fw->type);
            fprintf(f, ", \"type\": \"%s\"", esc);
        }
        if (fw->node >= 0) fprintf(f, ", \"node\": %d", fw->node);
        fputs(" }", f);
    }
    fputs(rd->firmware_count ? "\n  ],\n" : "],\n", f);
    fputs("  \"conditions\": [", f);
    for (int i = 0; i < rd->condition_count; i++) {
        const run_dir_condition_t *c = &rd->conditions[i];
        fprintf(f, "%s\n    { \"kind\": \"%s\", \"condition\": %s, \"ok\": %s",
                i ? "," : "", c->invariant ? "invariant" : "expect",
                c->condition, c->ok ? "true" : "false");
        if (c->t_ns >= 0) fprintf(f, ", \"t\": %" PRId64, c->t_ns);
        if (c->seq >= 0)  fprintf(f, ", \"seq\": %" PRId64, c->seq);
        fputs(" }", f);
    }
    fputs(rd->condition_count ? "\n  ],\n" : "],\n", f);
    {
        /* Each writer into its own buffer, so an empty one adds no comma. */
        fputs("  \"metrics\": {", f);
        int written = 0;
        for (int w = 0; w < rd->metrics_writer_count; w++) {
            char *buf = NULL; size_t len = 0;
            FILE *m = open_memstream(&buf, &len);
            if (!m) continue;
            int n = rd->write_metrics[w](rd->metrics_user[w], m, rd->simulation_time_ns);
            fclose(m);
            if (n > 0 && len > 0) {
                if (written) fputs(",", f);
                fwrite(buf, 1, len, f);
                written += n;
            }
            free(buf);
        }
        fputs(written ? "\n  },\n" : "},\n", f);
    }
    if (rd->t_regressions > 0)
        fprintf(f, "  \"event_time_regressions\": %" PRId64 ",\n", rd->t_regressions);
    fputs("  \"artifacts\": {", f);
    const char *sep = "";
    if (rd->events_written) {
        fprintf(f, "%s\n    \"events\": \"events.ndjson\"", sep); sep = ",";
    }
    if (started && rc == 0) {
        fprintf(f, "%s\n    \"replay\": \"scenario.replay.yaml\"", sep); sep = ",";
    }
    run_dir_path(rd, "config.effective.yaml", esc, sizeof(esc));
    if (access(esc, F_OK) == 0) {
        fprintf(f, "%s\n    \"config\": \"config.effective.yaml\"", sep); sep = ",";
    }
    if (started && write_capabilities(rd) == 0) {
        fprintf(f, "%s\n    \"capabilities\": \"capabilities.json\"", sep); sep = ",";
    }
    fputs(*sep ? "\n  }\n}\n" : "}\n}\n", f);
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
        fprintf(stderr, "--run-dir: cannot write %s: %s\n", path, strerror(errno));
        return -1;
    }
    free(rd->replay_config);
    rd->replay_config = NULL;
    return rc;
}
