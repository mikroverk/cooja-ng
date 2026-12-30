/*
 * Config tooling modes:
 *
 *   config-convert   <in.{json,yaml}> <out.yaml|->
 *   config-to-json   <in.{json,yaml}>
 *   config-schema    [1|2]
 *   config-roundtrip <config...>
 *   config-reject    <config...>
 *   config-depth
 *
 * The round-trip is the writer's correctness proof: for each file, load ->
 * write YAML -> load again must give the same normalized config, and writing
 * that second load must give byte-identical text (idempotence).  A field the
 * writer forgets shows up here as a mismatch, not as a quietly different
 * simulation later.
 */
#include "sim_config.h"
#include "../src/sim/sim_config_internal.h"   /* the two parse front ends */
#include "csim_version.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    buf[n] = '\0'; fclose(f); return buf;
}

static int write_to(const sim_normalized_config_t *cfg, const char *path,
                    const char *header) {
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); return -1; }
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s", path);
    char *sl = strrchr(dir, '/');
    if (sl) { if (sl == dir) sl[1] = '\0'; else *sl = '\0'; }
    else snprintf(dir, sizeof(dir), ".");
    int rc = sim_config_write_yaml(cfg, f, header, dir);
    fclose(f);
    return rc;
}

int run_config_convert(int argc, char **argv);
int run_config_convert(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: test_runner config-convert <in.{json,yaml}> <out.yaml|->\n");
        return 1;
    }
    sim_normalized_config_t cfg;
    if (sim_config_load(&cfg, argv[0]) != 0) return 1;
    char header[512];
    snprintf(header, sizeof(header), "converted from %s by cooja-ng %s", argv[0], CSIM_VERSION);
    int rc;
    if (strcmp(argv[1], "-") == 0) {          /* stdout: for tools that pipe it */
        /* config-relative paths come out relative to the current directory */
        rc = sim_config_write_yaml(&cfg, stdout, header, ".");
        fflush(stdout);
    } else {
        rc = write_to(&cfg, argv[1], header);
        if (rc == 0) printf("Wrote %s\n", argv[1]);
    }
    sim_config_free(&cfg);
    return rc == 0 ? 0 : 1;
}

/* The validated tree as JSON on stdout, for tools without a YAML parser.  The file must load as a
 * config first, so whatever is printed is something the simulator accepts. */
int run_config_to_json(int argc, char **argv);
int run_config_to_json(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "Usage: test_runner config-to-json <in.{json,yaml}>\n");
        return 1;
    }
    sim_normalized_config_t cfg;
    if (sim_config_load(&cfg, argv[0]) != 0) return 1;
    sim_config_free(&cfg);
    char *text = slurp(argv[0]);
    if (!text) { fprintf(stderr, "cannot read %s\n", argv[0]); return 1; }
    const char *ext = strrchr(argv[0], '.');
    cJSON *root = (ext && strcmp(ext, ".json") == 0)
                ? cJSON_Parse(text)
                : sim_config_yaml_to_cjson(text, strlen(text), argv[0]);
    free(text);
    if (!root) return 1;
    char *out = cJSON_Print(root);
    cJSON_Delete(root);
    if (!out) return 1;
    puts(out);
    free(out);
    return 0;
}

/* The schema the validator enforces, as JSON on stdout (default v2). */
int run_config_schema(int argc, char **argv);
int run_config_schema(int argc, char **argv) {
    int version = argc >= 1 ? atoi(argv[0]) : 2;
    if (argc > 1 || (version != 1 && version != 2)) {
        fprintf(stderr, "Usage: test_runner config-schema [1|2]\n");
        return 1;
    }
    cJSON *schema = sim_config_schema_cjson(version);
    char *out = cJSON_Print(schema);
    cJSON_Delete(schema);
    if (!out) return 1;
    puts(out);
    free(out);
    return 0;
}

/* Fields the v1 -> v2 lift legitimately changes; blanked before comparing. */
static void blank_lifted(sim_normalized_config_t *c) {
    c->version = 0;
    for (int i = 0; i < c->node_count; i++) memset(c->nodes[i].type_name, 0, sizeof(c->nodes[i].type_name));
    memset(c->mote_types, 0, sizeof(c->mote_types));
    memset(c->mote_type_firmware, 0, sizeof(c->mote_type_firmware));
    memset(c->mote_type_secure_firmware, 0, sizeof(c->mote_type_secure_firmware));
    c->mote_type_count = 0;
    c->js_script_inline = NULL;
    /* which paths were config-relative depends on where each copy lives */
    memset(c->rel_paths, 0, sizeof(c->rel_paths));
    c->rel_path_count = 0;
}

#define CHECK(cond, what) do { if (!(cond)) { printf("    mismatch: %s\n", what); bad++; } } while (0)

static int compare(const sim_normalized_config_t *a, const sim_normalized_config_t *b) {
    int bad = 0;
    CHECK(strcmp(a->title, b->title) == 0, "title");
    CHECK(strcmp(a->description, b->description) == 0, "description");
    CHECK(a->timeout_ms == b->timeout_ms, "timeout_ms");
    CHECK(a->seed == b->seed, "seed");
    CHECK(a->startup_delay_ms == b->startup_delay_ms, "startup_delay_ms");
    CHECK(a->speed == b->speed, "speed");
    CHECK(a->idle_skip == b->idle_skip, "idle_skip");
    CHECK(a->medium_type == b->medium_type, "medium type");
    CHECK(strcmp(a->medium_name, b->medium_name) == 0, "medium name");
    CHECK(a->tx_range == b->tx_range && a->interference_range == b->interference_range &&
          a->success_ratio_tx == b->success_ratio_tx && a->success_ratio_rx == b->success_ratio_rx,
          "medium parameters");
    CHECK(a->node_count == b->node_count, "node count");
    for (int i = 0; i < a->node_count && i < b->node_count; i++) {
        const sim_node_config_t *x = &a->nodes[i], *y = &b->nodes[i];
        char what[64]; snprintf(what, sizeof(what), "node[%d]", i);
        CHECK(strcmp(x->firmware, y->firmware) == 0 &&
              strcmp(x->secure_firmware, y->secure_firmware) == 0 && x->id == y->id &&
              x->has_position == y->has_position && x->x == y->x && x->y == y->y &&
              x->clock_deviation == y->clock_deviation, what);
        CHECK(x->has_peripherals == y->has_peripherals &&
              x->peripheral_count == y->peripheral_count &&
              memcmp(x->peripherals, y->peripherals, sizeof(x->peripherals)) == 0, what);
    }
    CHECK(a->plugin_count == b->plugin_count && memcmp(a->plugins, b->plugins, sizeof(a->plugins)) == 0, "plugins");
    CHECK(a->has_serial_socket == b->has_serial_socket && a->serial_socket_port == b->serial_socket_port &&
          a->serial_socket_node == b->serial_socket_node &&
          strcmp(a->serial_socket_command, b->serial_socket_command) == 0, "serial_socket");
    CHECK(a->has_test == b->has_test, "has_test");
    CHECK(memcmp(&a->test, &b->test, sizeof(a->test)) == 0, "test section");
    CHECK(a->has_js_script == b->has_js_script && strcmp(a->js_script_path, b->js_script_path) == 0, "js_script");
    CHECK((a->js_script_inline == NULL) == (b->js_script_inline == NULL) &&
          (!a->js_script_inline || strcmp(a->js_script_inline, b->js_script_inline) == 0),
          "js_script_inline");
    /* and everything else, bitwise, with the lifted fields blanked */
    sim_normalized_config_t ca = *a, cb = *b;
    blank_lifted(&ca); blank_lifted(&cb);
    CHECK(memcmp(&ca, &cb, sizeof(ca)) == 0, "remaining fields (bitwise)");
    return bad;
}

/* Make ./csim-roundtrip-deep-<pid>/d/d/.../d, deep enough that "../" per
 * level outweighs the absolute path of the current directory.  Returns the
 * number of d levels, or -1.  The length is the real path's, since that is
 * what the loader resolves to (a symlinked cwd can be much shorter).
 * The relative paths written from there must still fit a 255-byte
 * firmware field: about cwd + 12 + the image name, so a checkout deeper
 * than about 190 characters fails the deep copy (CI's is 35). */
static int make_deep_dir(char *out, size_t sz) {
    char cwd[PATH_MAX];
    if (!realpath(".", cwd)) return -1;
    int levels = (int)strlen(cwd) / 3 + 4;
    int n = snprintf(out, sz, "csim-roundtrip-deep-%d", (int)getpid());
    /* a failed run leaves its directory; a later run can reuse the pid */
    if (mkdir(out, 0700) != 0 && errno != EEXIST) return -1;
    for (int i = 0; i < levels; i++) {
        if ((size_t)n + 3 >= sz) return -1;
        n += snprintf(out + n, sz - (size_t)n, "/d");
        if (mkdir(out, 0700) != 0 && errno != EEXIST) return -1;
    }
    return levels;
}

static void remove_deep_dir(char *path, int levels) {
    for (int i = 0; i <= levels; i++) {
        rmdir(path);
        char *sl = strrchr(path, '/');
        if (sl) *sl = '\0';
    }
}

int run_config_roundtrip(int argc, char **argv);
int run_config_roundtrip(int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr, "Usage: test_runner config-roundtrip <config...>\n");
        return 1;
    }
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    char p1[1024], p2[1024], p3[2048];
    snprintf(p1, sizeof(p1), "%s/csim-roundtrip-%d-a.yaml", tmpdir, (int)getpid());
    snprintf(p2, sizeof(p2), "%s/csim-roundtrip-%d-b.yaml", tmpdir, (int)getpid());
    /* A third copy goes deep below the current directory, so its relative
     * paths ("../" per level) come out longer than the absolute paths they
     * resolve to.  A loader that resolves in place and leaves the old tail
     * behind fails here, wherever $TMPDIR is. */
    char deep[1536];
    int deep_levels = make_deep_dir(deep, sizeof(deep));
    if (deep_levels < 0) { fprintf(stderr, "cannot create a deep directory below .\n"); return 1; }
    snprintf(p3, sizeof(p3), "%s/csim-roundtrip-%d-c.yaml", deep, (int)getpid());

    int failed = 0, passed = 0;
    printf("=== Config round-trip: load -> YAML -> load ===\n");
    for (int i = 0; i < argc; i++) {
        const char *path = argv[i];
        int bad = 0;
        sim_normalized_config_t a, b, c;
        memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b)); memset(&c, 0, sizeof(c));
        if (sim_config_load(&a, path) != 0) { printf("  FAIL %s: does not load\n", path); failed++; continue; }
        if (write_to(&a, p1, NULL) != 0)     { printf("  FAIL %s: write\n", path); failed++; sim_config_free(&a); continue; }
        if (sim_config_load(&b, p1) != 0)    { printf("  FAIL %s: written YAML does not load back (see %s)\n", path, p1); failed++; sim_config_free(&a); continue; }
        bad += compare(&a, &b);
        if (write_to(&b, p2, NULL) != 0)     { bad++; printf("    mismatch: second write\n"); }
        else {
            char *t1 = slurp(p1), *t2 = slurp(p2);
            if (!t1 || !t2 || strcmp(t1, t2) != 0) { bad++; printf("    mismatch: writer is not idempotent (%s vs %s)\n", p1, p2); }
            free(t1); free(t2);
            if (sim_config_load(&c, p2) != 0) { bad++; printf("    mismatch: second YAML does not load\n"); }
            else { bad += compare(&b, &c); sim_config_free(&c); }
        }
        memset(&c, 0, sizeof(c));
        if (write_to(&a, p3, NULL) != 0)       { bad++; printf("    mismatch: deep write\n"); }
        else if (sim_config_load(&c, p3) != 0) { bad++; printf("    mismatch: YAML written %d levels deep does not load (see %s)\n", deep_levels, p3); }
        else {
            int d = compare(&a, &c);
            if (d) printf("    (the copy written %d levels deep, %s)\n", deep_levels, p3);
            bad += d;
            sim_config_free(&c);
        }
        sim_config_free(&a); sim_config_free(&b);
        if (bad) { printf("  FAIL %s (%d)\n", path, bad); failed++; }
        else     { printf("  PASS %s\n", path); passed++; }
    }
    if (!failed) { unlink(p1); unlink(p2); unlink(p3); remove_deep_dir(deep, deep_levels); }
    printf("\n--- Results: %d passed, %d failed ---\n", passed, failed);
    return failed;
}

/* config-reject <config...>: every file must be REFUSED by the loader.  This
 * is the fail-loudly half of the config contract under test — the fixtures
 * in test/configs/invalid/ each contain exactly one thing a config is not
 * allowed to contain (a typo'd key, a YAML anchor, a "Norway" boolean, ...),
 * and a loader that accepts any of them has a silent-green hole. */
int run_config_reject(int argc, char **argv);
int run_config_reject(int argc, char **argv) {
    int failed = 0, passed = 0;
    printf("=== Config rejection: each file must fail to load ===\n");
    /* Refused because it is not there proves nothing: an empty glob or a
     * renamed fixture would pass. */
    if (argc == 0) { printf("  FAIL: no configs given\n"); failed++; }
    for (int i = 0; i < argc; i++) {
        sim_normalized_config_t cfg;
        fprintf(stderr, "--- %s ---\n", argv[i]);
        if (access(argv[i], R_OK) != 0) {
            printf("  FAIL %s: no such file\n", argv[i]);
            failed++;
            continue;
        }
        int rc = sim_config_load(&cfg, argv[i]);
        if (rc == 0) { sim_config_free(&cfg); printf("  FAIL %s: loaded, but must be rejected\n", argv[i]); failed++; }
        else { printf("  PASS %s (rejected)\n", argv[i]); passed++; }
    }
    printf("\n--- Results: %d passed, %d failed ---\n", passed, failed);
    return failed;
}

/* config-depth: the nesting cap, at its boundary and far past it.  Both front
 * ends must accept a document whose root container holds 999 nested lists
 * (1000 containers: cJSON's CJSON_NESTING_LIMIT) and refuse one more -- the
 * same shape in both formats -- and must refuse a 200000-deep document
 * without running out of stack.  Parse level only: none of these would pass
 * the schema, so config-reject cannot tell the cap from the schema, and a
 * fixture deep enough to crash an uncapped parser depends on the host's stack
 * size.  (adversarial-input-review X7) */
static char *nested(int depth, int json) {
    const char *pre = json ? "{\"nodes\": " : "nodes: ";
    const char *post = json ? "}\n" : "\n";
    size_t len = strlen(pre) + 2 * (size_t)depth + strlen(post);
    char *buf = malloc(len + 1);
    if (!buf) return NULL;
    char *p = buf;
    p += sprintf(p, "%s", pre);
    memset(p, '[', (size_t)depth); p += depth;
    memset(p, ']', (size_t)depth); p += depth;
    sprintf(p, "%s", post);
    return buf;
}

static int parses(int depth, int json) {
    char *text = nested(depth, json);
    if (!text) return -1;
    cJSON *root = json ? cJSON_Parse(text)
                       : sim_config_yaml_to_cjson(text, strlen(text), "depth.yaml");
    int ok = root != NULL;
    cJSON_Delete(root);
    free(text);
    return ok;
}

int run_config_depth(int argc, char **argv);
int run_config_depth(int argc, char **argv) {
    (void)argc; (void)argv;
    static const struct { int depth, accept; } cases[] = {
        { 999, 1 }, { 1000, 0 }, { 200000, 0 },
    };
    int failed = 0, passed = 0;
    printf("=== Config nesting cap: YAML and JSON agree at the boundary ===\n");
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (int json = 0; json <= 1; json++) {
            int got = parses(cases[i].depth, json);
            const char *fmt = json ? "JSON" : "YAML";
            if (got == cases[i].accept) {
                printf("  PASS %s depth %d %s\n", fmt, cases[i].depth,
                       got ? "parsed" : "refused");
                passed++;
            } else {
                printf("  FAIL %s depth %d: %s\n", fmt, cases[i].depth,
                       got < 0 ? "out of memory"
                               : got ? "parsed, must be refused"
                                     : "refused, must parse");
                failed++;
            }
        }
    }
    printf("\n--- Results: %d passed, %d failed ---\n", passed, failed);
    return failed;
}
