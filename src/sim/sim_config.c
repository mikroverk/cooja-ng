/*
 * JSON simulation configuration loader.
 *
 * sim_config_load reads the file, parses JSON, and dispatches on the
 * top-level "version" key to a per-version parser (parse_v1 / parse_v2 —
 * §8.3).  Each parser populates the same normalized struct
 * (sim_normalized_config_t); the runtime consumes only that struct.
 */
#include "sim_config.h"
#include "sim_config_internal.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <math.h>
#include <unistd.h>

static int parse_v1(cJSON *root, sim_normalized_config_t *cfg);
static int parse_v2(cJSON *root, sim_normalized_config_t *cfg);

/* A duration in milliseconds the runner can hold: a whole number from 1 to
 * INT_MAX (24.8 days).  cJSON would clamp a larger one to INT_MAX and cut a
 * fraction off without a word. */
static int check_ms(const cJSON *v, const char *what, const char *path) {
    if (!cJSON_IsNumber(v)) return 0;
    double d = v->valuedouble;
    if (d >= 1 && d <= INT_MAX && d == (double)(int)d) return 0;
    fprintf(stderr, "%s: %s: %.17g is not a whole number of milliseconds from 1 to %d "
            "(24.8 days)\n", path, what, d, INT_MAX);
    return -1;
}

static int check_durations(const cJSON *root, const char *path) {
    int bad = check_ms(cJSON_GetObjectItemCaseSensitive(root, "timeout_ms"), "timeout_ms", path);
    const cJSON *test = cJSON_GetObjectItemCaseSensitive(root, "test");
    const cJSON *steps = test ? cJSON_GetObjectItemCaseSensitive(test, "steps") : NULL;
    const cJSON *st;
    int k = 0;
    cJSON_ArrayForEach(st, steps) {
        char what[48];
        snprintf(what, sizeof(what), "test step %d timeout_ms", ++k);
        bad |= check_ms(cJSON_GetObjectItemCaseSensitive(st, "timeout_ms"), what, path);
    }
    return bad;
}
static int v1_image_count(const sim_normalized_config_t *cfg);
/* "peripherals": [ { "chip": "mx25r6435f", "spim": 0, "cs": "P2.05" }, ... ]
 * cs is written the way the firmware prints it (P<port>.<pin>). */
static int parse_cs_pin(const char *txt, int *port, int *pin) {
    if (!txt || (txt[0] != 'P' && txt[0] != 'p')) return -1;
    char *end;
    long p = strtol(txt + 1, &end, 10);
    if (end == txt + 1 || *end != '.') return -1;
    long n = strtol(end + 1, &end, 10);
    if (*end != '\0' || p < 0 || p > 2 || n < 0 || n > 31) return -1;
    *port = (int)p; *pin = (int)n;
    return 0;
}

/* Optional display name: shown with the node id in the web UI.  Too long
 * is an error, like "meta": a name is never shown cut. */
static int parse_node_name(cJSON *node_item, sim_node_config_t *n, int idx) {
    cJSON *name = cJSON_GetObjectItemCaseSensitive(node_item, "name");
    if (!cJSON_IsString(name) || !name->valuestring) return 0;
    size_t len = strlen(name->valuestring);
    if (len >= sizeof(n->name)) {
        fprintf(stderr, "sim_config: node %d: 'name' is longer than %zu bytes\n",
                idx, sizeof(n->name) - 1);
        return -1;
    }
    memcpy(n->name, name->valuestring, len + 1);
    return 0;
}

/* Optional "meta": up to NODE_META_MAX entries of short strings or numbers,
 * kept as compact JSON for the web UI.  Anything else is an error, not
 * dropped: a config that loads shows what it says. */
#define NODE_META_MAX       8
#define NODE_META_MAX_KEY   32
#define NODE_META_MAX_VALUE 128
static int parse_node_meta(cJSON *node_item, sim_node_config_t *n, int idx) {
    cJSON *meta = cJSON_GetObjectItemCaseSensitive(node_item, "meta");
    if (!meta) return 0;
    if (!cJSON_IsObject(meta)) {
        fprintf(stderr, "sim_config: node %d: 'meta' must be a mapping\n", idx);
        return -1;
    }
    int count = 0;
    cJSON *e;
    cJSON_ArrayForEach(e, meta) {
        if (++count > NODE_META_MAX) {
            fprintf(stderr, "sim_config: node %d: 'meta' has more than %d entries\n",
                    idx, NODE_META_MAX);
            return -1;
        }
        /* JSON allows a key twice and cJSON keeps both; the YAML the
         * config is saved as does not, so refuse it here. */
        if (cJSON_GetObjectItemCaseSensitive(meta, e->string) != e) {
            fprintf(stderr, "sim_config: node %d: 'meta' has the key '%s' twice\n",
                    idx, e->string);
            return -1;
        }
        size_t klen = strlen(e->string);
        if (klen == 0 || klen > NODE_META_MAX_KEY) {
            fprintf(stderr, "sim_config: node %d: 'meta' key '%s' must be 1 to %d bytes\n",
                    idx, e->string, NODE_META_MAX_KEY);
            return -1;
        }
        if (cJSON_IsString(e) && strlen(e->valuestring) > NODE_META_MAX_VALUE) {
            fprintf(stderr, "sim_config: node %d: 'meta.%s' is longer than %d bytes\n",
                    idx, e->string, NODE_META_MAX_VALUE);
            return -1;
        }
        if (!cJSON_IsString(e) && !cJSON_IsNumber(e)) {
            fprintf(stderr, "sim_config: node %d: 'meta.%s' must be a string or a number\n",
                    idx, e->string);
            return -1;
        }
    }
    char *json = cJSON_PrintUnformatted(meta);
    if (!json) return -1;
    size_t len = strlen(json);
    if (len >= sizeof(n->meta)) {
        fprintf(stderr, "sim_config: node %d: 'meta' is %zu bytes as JSON (at most %zu)\n",
                idx, len, sizeof(n->meta) - 1);
        free(json);
        return -1;
    }
    memcpy(n->meta, json, len + 1);
    free(json);
    return 0;
}

static int parse_node_peripherals(cJSON *node_item, sim_node_config_t *n, int idx) {
    cJSON *list = cJSON_GetObjectItemCaseSensitive(node_item, "peripherals");
    if (!list) return 0;
    if (!cJSON_IsArray(list)) {
        fprintf(stderr, "sim_config: node %d 'peripherals' must be a list\n", idx);
        return -1;
    }
    n->has_peripherals = 1;
    n->peripheral_count = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, list) {
        if (n->peripheral_count >= MAX_NODE_PERIPHERALS) {
            fprintf(stderr, "sim_config: node %d has more than %d peripherals\n",
                    idx, MAX_NODE_PERIPHERALS);
            return -1;
        }
        sim_peripheral_config_t *pc = &n->peripherals[n->peripheral_count];
        cJSON *chip = cJSON_GetObjectItemCaseSensitive(item, "chip");
        cJSON *spim = cJSON_GetObjectItemCaseSensitive(item, "spim");
        cJSON *cs   = cJSON_GetObjectItemCaseSensitive(item, "cs");
        if (!cJSON_IsString(chip) || !chip->valuestring[0] ||
            !cJSON_IsNumber(spim) || !cJSON_IsString(cs)) {
            fprintf(stderr, "sim_config: node %d peripherals[%d] needs chip (string), "
                    "spim (number) and cs (\"P<port>.<pin>\")\n", idx, n->peripheral_count);
            return -1;
        }
        if (parse_cs_pin(cs->valuestring, &pc->cs_port, &pc->cs_pin) != 0) {
            fprintf(stderr, "sim_config: node %d peripherals[%d]: bad cs '%s' "
                    "(want P<0-2>.<0-31>)\n", idx, n->peripheral_count, cs->valuestring);
            return -1;
        }
        snprintf(pc->chip, sizeof(pc->chip), "%s", chip->valuestring);
        pc->spim = spim->valueint;
        n->peripheral_count++;
    }
    return 0;
}

static void parse_medium_object(cJSON *medium, sim_normalized_config_t *cfg);
static void parse_description(cJSON *root, sim_normalized_config_t *cfg);
static int  parse_test(cJSON *test, sim_normalized_config_t *cfg);

/* A file a config names is looked up next to the config first: "~/" is the
 * home directory, and a relative path that exists relative to the config's
 * directory becomes that file's absolute path.  Otherwise the path is left as
 * written and opened relative to the current directory, as it always was —
 * every config in the repo names repo-root paths and is run from there, so
 * those load exactly as before.  A config in the current directory keeps its
 * paths as written (they name the same files).  Last, cngsim's bundled
 * examples directory (sim_config_set_last_lookup_dir). */
static char g_last_lookup_dir[512];

void sim_config_set_last_lookup_dir(const char *dir) {
    snprintf(g_last_lookup_dir, sizeof(g_last_lookup_dir), "%s", dir ? dir : "");
}

/* Remembered, so the writer can name it relative again. */
static void note_rel_path(sim_normalized_config_t *cfg, const char *p) {
    for (int i = 0; i < cfg->rel_path_count; i++)
        if (strcmp(cfg->rel_paths[i], p) == 0) return;
    if (cfg->rel_path_count < SIM_CONFIG_MAX_REL_PATHS && strlen(p) < sizeof(cfg->rel_paths[0]))
        snprintf(cfg->rel_paths[cfg->rel_path_count++], sizeof(cfg->rel_paths[0]), "%s", p);
}

/* Replace a path in place, clearing what the old one left past the new
 * one's end: a shorter path would otherwise keep the old tail, and the
 * config round-trip compares the struct bitwise. */
static void set_path(char *p, size_t sz, const char *s) {
    memset(p, 0, sz);
    snprintf(p, sz, "%s", s);
}

/* `dir_is_cwd`: the config is in the current directory, so a relative path
 * means the same file either way and is kept exactly as written. */
static void resolve_one(sim_normalized_config_t *cfg, char *p, size_t sz,
                        const char *dir, int dir_is_cwd) {
    if (!p[0]) return;
    char buf[1024];
    if (p[0] == '~' && p[1] == '/') {
        const char *home = getenv("HOME");
        if (!home || !*home) return;
        snprintf(buf, sizeof(buf), "%s%s", home, p + 1);
        if (strlen(buf) < sz) set_path(p, sz, buf);
        return;
    }
    if (p[0] == '/') return;
    char real[PATH_MAX];
    if (dir_is_cwd) {
        if (access(p, F_OK) == 0) { note_rel_path(cfg, p); return; }
    } else {
        snprintf(buf, sizeof(buf), "%s/%s", dir, p);
        if (access(buf, F_OK) == 0 && realpath(buf, real) && strlen(real) < sz) {
            set_path(p, sz, real);
            note_rel_path(cfg, real);
            return;
        }
        if (access(p, F_OK) == 0) {
            if (!cfg->cwd_fallback[0])               /* found from the cwd only */
                snprintf(cfg->cwd_fallback, sizeof(cfg->cwd_fallback), "%s", p);
            return;
        }
    }
    if (g_last_lookup_dir[0]) {
        snprintf(buf, sizeof(buf), "%s/%s", g_last_lookup_dir, p);
        if (access(buf, F_OK) == 0 && realpath(buf, real) && strlen(real) < sz) {
            if (!cfg->bundled_fallback[0])
                snprintf(cfg->bundled_fallback, sizeof(cfg->bundled_fallback), "%s", p);
            set_path(p, sz, real);
        }
    }
}

static void resolve_paths(sim_normalized_config_t *cfg, const char *config_path) {
    char dir[512] = "";
    const char *slash = strrchr(config_path, '/');
    if (slash && (size_t)(slash - config_path) < sizeof(dir))
        snprintf(dir, sizeof(dir), "%.*s", (int)(slash - config_path), config_path);
    if (slash == config_path) snprintf(dir, sizeof(dir), "/");
    char real_dir[PATH_MAX], real_cwd[PATH_MAX];
    int dir_is_cwd = !dir[0] ||
                     (realpath(dir, real_dir) && realpath(".", real_cwd) &&
                      strcmp(real_dir, real_cwd) == 0);
#define RESOLVE(field) resolve_one(cfg, (field), sizeof(field), dir, dir_is_cwd)
    for (int i = 0; i < cfg->node_count; i++) {
        RESOLVE(cfg->nodes[i].firmware);
        RESOLVE(cfg->nodes[i].secure_firmware);
    }
    for (int t = 0; t < cfg->mote_type_count && t < SIM_MAX_MOTE_TYPES; t++) {
        RESOLVE(cfg->mote_types[t].firmware);
        RESOLVE(cfg->mote_types[t].secure_firmware);
        RESOLVE(cfg->mote_type_firmware[t]);
        RESOLVE(cfg->mote_type_secure_firmware[t]);
    }
    RESOLVE(cfg->js_script_path);
    for (int i = 0; i < cfg->overlay_count; i++)
        RESOLVE(cfg->overlays[i]);
#undef RESOLVE
}

int sim_config_load(sim_normalized_config_t *cfg, const char *json_path) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->version = 1;         /* default; overridden by the "version" key */
    cfg->timeout_ms = 20000;  /* default */
    cfg->tx_range = 50.0;
    cfg->interference_range = 100.0;
    cfg->success_ratio_tx = 1.0;
    cfg->success_ratio_rx = 1.0;

    /* Read file */
    FILE *f = fopen(json_path, "rb");
    if (!f) {
        fprintf(stderr, "sim_config: cannot open '%s'\n", json_path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);

    /* ftell returns -1 on an unseekable stream (e.g. json_path is a
     * directory — fopen "rb" of one succeeds on Linux).  Without this
     * guard, len==-1 makes malloc(0) then fread((size_t)-1) and buf[-1]. */
    #define SIM_CONFIG_MAX (16L * 1024L * 1024L)   /* 16 MB — no sane config approaches this */
    if (len < 0 || len > SIM_CONFIG_MAX) {
        fclose(f);
        fprintf(stderr, "sim_config: '%s' is not a readable config file\n", json_path);
        return -1;
    }

    char *buf = malloc((size_t)len + 1);
    if (!buf) {
        fclose(f);
        fprintf(stderr, "sim_config: out of memory\n");
        return -1;
    }
    if (fread(buf, 1, (size_t)len, f) != (size_t)len) {
        fclose(f);
        free(buf);
        fprintf(stderr, "sim_config: read error on '%s'\n", json_path);
        return -1;
    }
    buf[len] = '\0';
    fclose(f);

    /* Parse: the extension picks the front end, both yield one cJSON tree. */
    cJSON *root = NULL;
    const char *ext = strrchr(json_path, '.');
    if (ext && (strcmp(ext, ".yaml") == 0 || strcmp(ext, ".yml") == 0)) {
        root = sim_config_yaml_to_cjson(buf, (size_t)len, json_path);
        free(buf);
        if (!root) return -1;                 /* diagnostic already printed */
    } else if (ext && strcmp(ext, ".json") == 0) {
        root = cJSON_Parse(buf);
        if (!root) {
            /* The error pointer points into buf: report before freeing it. */
            const char *err = cJSON_GetErrorPtr();
            fprintf(stderr, "%s: JSON parse error near: %.40s\n", json_path,
                    err ? err : "(unknown)");
            free(buf);
            return -1;
        }
        free(buf);
    } else {
        free(buf);
        fprintf(stderr, "%s: unknown config extension '%s' (use .yaml, .yml or .json)\n",
                json_path, ext ? ext : "");
        return -1;
    }

    /* Dispatch on the schema version (absent/1 = legacy v1). */
    cJSON *ver = cJSON_GetObjectItem(root, "version");
    if (cJSON_IsNumber(ver))
        cfg->version = ver->valueint;

    /* Every key known, every value the right type — or the load fails. */
    if (sim_config_validate_tree(root, cfg->version, json_path) != 0 ||
        check_durations(root, json_path) != 0) {
        cJSON_Delete(root);
        return -1;
    }

    int rc = (cfg->version >= 2) ? parse_v2(root, cfg) : parse_v1(root, cfg);
    cJSON_Delete(root);
    if (rc != 0) {
        fprintf(stderr, "%s: invalid config (see above)\n", json_path);
        return rc;
    }

    /* Auto-assign IDs for nodes without explicit id */
    for (int i = 0; i < cfg->node_count; i++) {
        if (cfg->nodes[i].id == 0)
            cfg->nodes[i].id = i + 1;
    }
    /* Two nodes with one id would share an address and a console label;
     * a layout ({ id: 2, count: 16 }) followed by { id: 10 } makes it easy. */
    for (int i = 0; i < cfg->node_count; i++) {
        for (int j = 0; j < i; j++) {
            if (cfg->nodes[i].id == cfg->nodes[j].id) {
                fprintf(stderr, "%s: node id %d is used twice (nodes %d and %d "
                        "in the expanded list)\n", json_path, cfg->nodes[i].id,
                        j + 1, i + 1);
                return -1;
            }
        }
    }
    resolve_paths(cfg, json_path);
    /* Each distinct image becomes a mote type when the config is saved,
     * which is always as v2, so a v1 config is held to the same limit:
     * otherwise it loads and runs, and the file Save writes is refused.
     * Counted after resolving, on the paths the writer sees. */
    if (cfg->version < 2) {
        int images = v1_image_count(cfg);
        if (images > SIM_MAX_MOTE_TYPES) {
            fprintf(stderr, "%s: %d distinct firmware images, but a config can "
                    "have at most %d mote types\n", json_path, images,
                    SIM_MAX_MOTE_TYPES);
            return -1;
        }
    }
    return 0;
}

static int same_image(const char *fw, const char *sfw,
                       const char *fw2, const char *sfw2) {
    return strcmp(fw, fw2) == 0 && strcmp(sfw, sfw2) == 0;
}

/* The number of mote types a v1 config becomes when written as v2, counted
 * as the YAML writer's build_types() does: every listed mote type, then
 * each node image pair not seen yet. */
static int v1_image_count(const sim_normalized_config_t *cfg) {
    int n = cfg->mote_type_count;
    for (int i = 0; i < cfg->node_count; i++) {
        const sim_node_config_t *a = &cfg->nodes[i];
        int seen = 0;
        for (int t = 0; t < cfg->mote_type_count && !seen; t++)
            seen = same_image(a->firmware, a->secure_firmware,
                              cfg->mote_type_firmware[t],
                              cfg->mote_type_secure_firmware[t]);
        for (int k = 0; k < i && !seen; k++)
            seen = same_image(a->firmware, a->secure_firmware,
                              cfg->nodes[k].firmware, cfg->nodes[k].secure_firmware);
        if (!seen) n++;
    }
    return n;
}

/* v1 (legacy) JSON → normalized config.  Verbatim move of the original
 * parse body; populates cfg from `root` and leaves cJSON_Delete + node-ID
 * auto-assignment to the caller. */
static int parse_v1(cJSON *root, sim_normalized_config_t *cfg) {
    /* Extract top-level fields */
    cJSON *title = cJSON_GetObjectItemCaseSensitive(root, "title");
    if (cJSON_IsString(title) && title->valuestring) {
        snprintf(cfg->title, sizeof(cfg->title), "%s", title->valuestring);
    }
    parse_description(root, cfg);

    cJSON *timeout = cJSON_GetObjectItemCaseSensitive(root, "timeout_ms");
    if (cJSON_IsNumber(timeout)) {
        cfg->timeout_ms = timeout->valueint;
    }

    cJSON *seed = cJSON_GetObjectItemCaseSensitive(root, "seed");
    if (cJSON_IsNumber(seed)) {
        cfg->seed = seed->valueint;
    }

    cJSON *startup_delay = cJSON_GetObjectItemCaseSensitive(root, "startup_delay_ms");
    if (cJSON_IsNumber(startup_delay)) {
        cfg->startup_delay_ms = startup_delay->valueint;
    }

    cfg->idle_skip = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "idle_skip"));

    cJSON *speed = cJSON_GetObjectItemCaseSensitive(root, "speed");
    if (cJSON_IsNumber(speed)) {
        cfg->speed = speed->valuedouble;
    }

    /* Parse optional radiomedium object */
    parse_medium_object(cJSON_GetObjectItemCaseSensitive(root, "radiomedium"), cfg);

    /* Parse nodes array */
    cJSON *nodes = cJSON_GetObjectItemCaseSensitive(root, "nodes");
    if (!cJSON_IsArray(nodes)) {
        fprintf(stderr, "sim_config: 'nodes' array not found\n");
        return -1;  /* caller (sim_config_load) owns cJSON_Delete(root) */
    }

    int count = 0;
    cJSON *node_item;
    cJSON_ArrayForEach(node_item, nodes) {
        if (count >= MAX_SIM_NODES) {
            fprintf(stderr, "sim_config: too many nodes (max %d)\n", MAX_SIM_NODES);
            return -1;
        }

        cJSON *fw = cJSON_GetObjectItemCaseSensitive(node_item, "firmware");
        if (!cJSON_IsString(fw) || !fw->valuestring) {
            fprintf(stderr, "sim_config: node %d missing 'firmware' field\n", count);
            return -1;  /* caller owns cJSON_Delete(root) */
        }

        snprintf(cfg->nodes[count].firmware,
                 sizeof(cfg->nodes[count].firmware),
                 "%s", fw->valuestring);

        /* Optional TrustZone-M Secure-world image (loaded first) */
        cJSON *sfw = cJSON_GetObjectItemCaseSensitive(node_item, "secure_firmware");
        if (cJSON_IsString(sfw) && sfw->valuestring)
            snprintf(cfg->nodes[count].secure_firmware,
                     sizeof(cfg->nodes[count].secure_firmware),
                     "%s", sfw->valuestring);

        if (parse_node_name(node_item, &cfg->nodes[count], count) != 0 ||
            parse_node_meta(node_item, &cfg->nodes[count], count) != 0)
            return -1;  /* caller owns cJSON_Delete(root) */

        cJSON *id = cJSON_GetObjectItemCaseSensitive(node_item, "id");
        if (cJSON_IsNumber(id)) {
            cfg->nodes[count].id = id->valueint;
        } else {
            cfg->nodes[count].id = 0;  /* auto-assign */
        }

        /* Optional position */
        cJSON *xval = cJSON_GetObjectItemCaseSensitive(node_item, "x");
        cJSON *yval = cJSON_GetObjectItemCaseSensitive(node_item, "y");
        if (cJSON_IsNumber(xval) && cJSON_IsNumber(yval)) {
            cfg->nodes[count].x = xval->valuedouble;
            cfg->nodes[count].y = yval->valuedouble;
            cfg->nodes[count].has_position = 1;
        }

        /* Optional clock deviation (Cooja MspClock deviation) */
        cJSON *dev = cJSON_GetObjectItemCaseSensitive(node_item, "clock_deviation");
        cfg->nodes[count].clock_deviation = cJSON_IsNumber(dev) ? dev->valuedouble : 1.0;

        if (parse_node_peripherals(node_item, &cfg->nodes[count], count) != 0)
            return -1;

        count++;
    }
    cfg->node_count = count;

    /* Parse optional test section */
    cJSON *test = cJSON_GetObjectItemCaseSensitive(root, "test");
    if (cJSON_IsObject(test) && parse_test(test, cfg) != 0)
        return -1;

    /* Parse mote_types array (for dynamic node creation) */
    cJSON *mt_arr = cJSON_GetObjectItem(root, "mote_types");
    if (cJSON_IsArray(mt_arr)) {
        int ti = 0;
        cJSON *mt_item;
        cJSON_ArrayForEach(mt_item, mt_arr) {
            if (ti >= SIM_MAX_MOTE_TYPES) {
                fprintf(stderr, "sim_config: too many mote types (max %d)\n",
                        SIM_MAX_MOTE_TYPES);
                return -1;
            }
            cJSON *fw = cJSON_GetObjectItem(mt_item, "firmware");
            if (cJSON_IsString(fw) && fw->valuestring)
                strncpy(cfg->mote_type_firmware[ti], fw->valuestring, 255);
            cJSON *sfw = cJSON_GetObjectItem(mt_item, "secure_firmware");
            if (cJSON_IsString(sfw) && sfw->valuestring)
                strncpy(cfg->mote_type_secure_firmware[ti], sfw->valuestring, 255);
            ti++;
        }
        cfg->mote_type_count = ti;
    }

    /* Parse serial_socket config */
    cJSON *ss = cJSON_GetObjectItem(root, "serial_socket");
    if (cJSON_IsObject(ss)) {
        cfg->has_serial_socket = 1;
        cfg->serial_socket_port = 60001;  /* default */

        cJSON *ss_port = cJSON_GetObjectItem(ss, "port");
        if (cJSON_IsNumber(ss_port))
            cfg->serial_socket_port = ss_port->valueint;

        cJSON *ss_node = cJSON_GetObjectItem(ss, "node");
        if (cJSON_IsNumber(ss_node))
            cfg->serial_socket_node = ss_node->valueint;

        cJSON *ss_cmd = cJSON_GetObjectItem(ss, "command");
        if (cJSON_IsString(ss_cmd) && ss_cmd->valuestring)
            snprintf(cfg->serial_socket_command, sizeof(cfg->serial_socket_command),
                     "%s", ss_cmd->valuestring);
    }

    return 0;
}

/* Free-text "description" (or the legacy "note") at the root — kept so the
 * writer can round-trip it. */
static void parse_description(cJSON *root, sim_normalized_config_t *cfg) {
    cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "description");
    if (!cJSON_IsString(d)) d = cJSON_GetObjectItemCaseSensitive(root, "note");
    if (cJSON_IsString(d) && d->valuestring)
        snprintf(cfg->description, sizeof(cfg->description), "%s", d->valuestring);
}

/* Shared medium-object parser (v1 "radiomedium" / v2 "medium").  No-op when
 * `medium` is not an object. */
static void parse_medium_object(cJSON *medium, sim_normalized_config_t *cfg) {
    if (!cJSON_IsObject(medium)) return;
    cJSON *mtype = cJSON_GetObjectItemCaseSensitive(medium, "type");
    if (cJSON_IsString(mtype) && mtype->valuestring) {
        snprintf(cfg->medium_name, sizeof(cfg->medium_name), "%s",
                 mtype->valuestring);
        if (strcmp(mtype->valuestring, "udgm") == 0)
            cfg->medium_type = 1;  /* RADIO_MEDIUM_UDGM */
    }

    cJSON *val;
    val = cJSON_GetObjectItemCaseSensitive(medium, "tx_range");
    if (cJSON_IsNumber(val)) cfg->tx_range = val->valuedouble;

    val = cJSON_GetObjectItemCaseSensitive(medium, "interference_range");
    if (cJSON_IsNumber(val)) cfg->interference_range = val->valuedouble;

    val = cJSON_GetObjectItemCaseSensitive(medium, "success_ratio_tx");
    if (cJSON_IsNumber(val)) cfg->success_ratio_tx = val->valuedouble;

    val = cJSON_GetObjectItemCaseSensitive(medium, "success_ratio_rx");
    if (cJSON_IsNumber(val)) cfg->success_ratio_rx = val->valuedouble;
}

/* Shared test-section parser (v1 + v2 use the same "test" schema).  Sets
 * cfg->has_test and fills cfg->test/js_script.  Returns -1 on a malformed
 * step (missing 'wait'); the caller owns cJSON_Delete(root). */
static int parse_test(cJSON *test, sim_normalized_config_t *cfg) {
    cfg->has_test = 1;

    cJSON *desc = cJSON_GetObjectItemCaseSensitive(test, "description");
    if (cJSON_IsString(desc) && desc->valuestring)
        snprintf(cfg->test.description, sizeof(cfg->test.description), "%s",
                 desc->valuestring);

    /* Check for JavaScript test script */
    cJSON *js_path = cJSON_GetObjectItemCaseSensitive(test, "js_script");
    if (cJSON_IsString(js_path) && js_path->valuestring) {
        snprintf(cfg->js_script_path, sizeof(cfg->js_script_path),
                 "%s", js_path->valuestring);
        cfg->has_js_script = 1;
    }
    cJSON *js_inline = cJSON_GetObjectItemCaseSensitive(test, "js_script_inline");
    if (cJSON_IsString(js_inline) && js_inline->valuestring) {
        cfg->js_script_inline = strdup(js_inline->valuestring);
        cfg->has_js_script = 1;
    }

    /* Parse test steps */
    cJSON *steps = cJSON_GetObjectItemCaseSensitive(test, "steps");
    if (cJSON_IsArray(steps)) {
        int si = 0;
        cJSON *step_item;
        cJSON_ArrayForEach(step_item, steps) {
            if (si >= MAX_TEST_STEPS) {
                fprintf(stderr, "sim_config: too many test steps (max %d)\n",
                        MAX_TEST_STEPS);
                return -1;
            }
            sim_test_step_t *s = &cfg->test.steps[si];
            s->node = -1;
            s->count = 1;
            s->timeout_ms = 0;

            cJSON *wait = cJSON_GetObjectItemCaseSensitive(step_item, "wait");
            if (cJSON_IsString(wait) && wait->valuestring) {
                snprintf(s->pattern, sizeof(s->pattern), "%s",
                         wait->valuestring);
            } else {
                fprintf(stderr, "sim_config: test step %d missing 'wait'\n", si);
                return -1;  /* caller owns cJSON_Delete(root) */
            }

            cJSON *snode = cJSON_GetObjectItemCaseSensitive(step_item, "node");
            if (cJSON_IsNumber(snode))
                s->node = snode->valueint;

            cJSON *scount = cJSON_GetObjectItemCaseSensitive(step_item, "count");
            if (cJSON_IsNumber(scount))
                s->count = scount->valueint;

            cJSON *stimeout = cJSON_GetObjectItemCaseSensitive(step_item, "timeout_ms");
            if (cJSON_IsNumber(stimeout))
                s->timeout_ms = stimeout->valueint;

            si++;
        }
        cfg->test.step_count = si;
    }

    /* Parse fail_on patterns */
    cJSON *fail_on = cJSON_GetObjectItemCaseSensitive(test, "fail_on");
    if (cJSON_IsArray(fail_on)) {
        int fi = 0;
        cJSON *fp;
        cJSON_ArrayForEach(fp, fail_on) {
            if (fi >= MAX_FAIL_PATTERNS) {
                fprintf(stderr, "sim_config: too many fail_on patterns (max %d)\n",
                        MAX_FAIL_PATTERNS);
                return -1;
            }
            if (cJSON_IsString(fp) && fp->valuestring) {
                snprintf(cfg->test.fail_on[fi], sizeof(cfg->test.fail_on[fi]),
                         "%s", fp->valuestring);
                fi++;
            }
        }
        cfg->test.fail_on_count = fi;
    }

    /* Parse timeout_is_success */
    cJSON *tis = cJSON_GetObjectItemCaseSensitive(test, "timeout_is_success");
    if (cJSON_IsTrue(tis))
        cfg->test.timeout_is_success = 1;

    /* Parse validators array */
    cJSON *validators = cJSON_GetObjectItemCaseSensitive(test, "validators");
    if (cJSON_IsArray(validators)) {
        int vi = 0;
        cJSON *val_item;
        cJSON_ArrayForEach(val_item, validators) {
            if (vi >= MAX_TEST_VALIDATORS) {
                fprintf(stderr, "sim_config: too many validators (max %d)\n",
                        MAX_TEST_VALIDATORS);
                return -1;
            }
            sim_test_validator_t *v = &cfg->test.validators[vi];
            v->node = -1;
            v->min_count = 1;

            cJSON *vpat = cJSON_GetObjectItemCaseSensitive(val_item, "pattern");
            if (cJSON_IsString(vpat) && vpat->valuestring) {
                snprintf(v->pattern, sizeof(v->pattern), "%s",
                         vpat->valuestring);
            } else {
                fprintf(stderr, "sim_config: validator %d missing 'pattern'\n", vi);
                continue;
            }

            cJSON *vmin = cJSON_GetObjectItemCaseSensitive(val_item, "min_count");
            if (cJSON_IsNumber(vmin))
                v->min_count = vmin->valueint;

            cJSON *vnode = cJSON_GetObjectItemCaseSensitive(val_item, "node");
            if (cJSON_IsNumber(vnode))
                v->node = vnode->valueint;

            vi++;
        }
        cfg->test.validator_count = vi;
    }

    /* Parse metrics array (agent-sim M4 log-convention metrics) */
    cJSON *metrics = cJSON_GetObjectItemCaseSensitive(test, "metrics");
    if (cJSON_IsArray(metrics)) {
        int mi = 0;
        cJSON *m_item;
        cJSON_ArrayForEach(m_item, metrics) {
            if (mi >= MAX_TEST_METRICS) {
                fprintf(stderr, "sim_config: too many metrics (max %d)\n", MAX_TEST_METRICS);
                break;
            }
            sim_test_metric_t *m = &cfg->test.metrics[mi];
            memset(m, 0, sizeof(*m));
            m->node = -1;
            m->send_node = -1;
            cJSON *f;
            f = cJSON_GetObjectItemCaseSensitive(m_item, "name");
            if (cJSON_IsString(f) && f->valuestring) snprintf(m->name, sizeof(m->name), "%s", f->valuestring);
            f = cJSON_GetObjectItemCaseSensitive(m_item, "kind");
            if (cJSON_IsString(f) && f->valuestring) snprintf(m->kind, sizeof(m->kind), "%s", f->valuestring);
            f = cJSON_GetObjectItemCaseSensitive(m_item, "pattern");
            if (cJSON_IsString(f) && f->valuestring) snprintf(m->pattern, sizeof(m->pattern), "%s", f->valuestring);
            f = cJSON_GetObjectItemCaseSensitive(m_item, "node");
            if (cJSON_IsNumber(f)) m->node = f->valueint;
            f = cJSON_GetObjectItemCaseSensitive(m_item, "identity");
            if (cJSON_IsString(f) && f->valuestring) snprintf(m->identity, sizeof(m->identity), "%s", f->valuestring);
            cJSON *send = cJSON_GetObjectItemCaseSensitive(m_item, "send");
            if (cJSON_IsObject(send)) {
                f = cJSON_GetObjectItemCaseSensitive(send, "pattern");
                if (cJSON_IsString(f) && f->valuestring) snprintf(m->send_pattern, sizeof(m->send_pattern), "%s", f->valuestring);
                f = cJSON_GetObjectItemCaseSensitive(send, "node");
                if (cJSON_IsNumber(f)) m->send_node = f->valueint;
            }
            if (!m->name[0] || !m->kind[0] || !m->pattern[0]) {
                fprintf(stderr, "sim_config: metric %d needs name, kind and pattern\n", mi);
                continue;
            }
            if (strcmp(m->kind, "sequence") != 0 && strcmp(m->kind, "latency") != 0) {
                fprintf(stderr, "sim_config: metric '%s': unknown kind '%s' (sequence|latency)\n", m->name, m->kind);
                continue;
            }
            if (strcmp(m->kind, "latency") == 0 && !m->send_pattern[0]) {
                fprintf(stderr, "sim_config: metric '%s': latency needs send.pattern\n", m->name);
                continue;
            }
            mi++;
        }
        cfg->test.metric_count = mi;
    }

    /* Parse actions array */
    cJSON *actions = cJSON_GetObjectItemCaseSensitive(test, "actions");
    if (cJSON_IsArray(actions)) {
        int ai = 0;
        cJSON *act_item;
        cJSON_ArrayForEach(act_item, actions) {
            if (ai >= MAX_TEST_ACTIONS) {
                fprintf(stderr, "sim_config: too many test actions (max %d)\n",
                        MAX_TEST_ACTIONS);
                return -1;
            }
            sim_test_action_t *a = &cfg->test.actions[ai];
            memset(a, 0, sizeof(*a));

            cJSON *at_ms = cJSON_GetObjectItemCaseSensitive(act_item, "at_ms");
            if (cJSON_IsNumber(at_ms))
                a->at_ms = (int64_t)at_ms->valuedouble;

            cJSON *atype = cJSON_GetObjectItemCaseSensitive(act_item, "type");
            if (cJSON_IsString(atype) && atype->valuestring) {
                if (strcmp(atype->valuestring, "move") == 0)
                    a->type = TEST_ACTION_MOVE;
                else if (strcmp(atype->valuestring, "send") == 0)
                    a->type = TEST_ACTION_SEND;
                else if (strcmp(atype->valuestring, "remove") == 0)
                    a->type = TEST_ACTION_REMOVE;
                else if (strcmp(atype->valuestring, "add") == 0)
                    a->type = TEST_ACTION_ADD;
                else if (strcmp(atype->valuestring, "send_all") == 0)
                    a->type = TEST_ACTION_SEND_ALL;
            }

            cJSON *anode = cJSON_GetObjectItemCaseSensitive(act_item, "node");
            if (cJSON_IsNumber(anode))
                a->node = anode->valueint;

            cJSON *ax = cJSON_GetObjectItemCaseSensitive(act_item, "x");
            if (cJSON_IsNumber(ax)) a->x = ax->valuedouble;

            cJSON *ay = cJSON_GetObjectItemCaseSensitive(act_item, "y");
            if (cJSON_IsNumber(ay)) a->y = ay->valuedouble;

            cJSON *adata = cJSON_GetObjectItemCaseSensitive(act_item, "data");
            if (cJSON_IsString(adata) && adata->valuestring)
                snprintf(a->data, sizeof(a->data), "%s", adata->valuestring);

            cJSON *amt = cJSON_GetObjectItemCaseSensitive(act_item, "mote_type");
            if (cJSON_IsNumber(amt)) a->mote_type = amt->valueint;

            ai++;
        }
        cfg->test.action_count = ai;
    }
    return 0;
}

/* Resolve a v2 node's named mote-type; returns NULL if the name is not in
 * cfg->mote_types[]. */
static const sim_mote_type_t *resolve_mote_type(const sim_normalized_config_t *cfg,
                                                const char *name) {
    for (int i = 0; i < cfg->mote_type_count; i++)
        if (strcmp(cfg->mote_types[i].name, name) == 0)
            return &cfg->mote_types[i];
    return NULL;
}

/* A node entry with `count` and `layout` stands for several nodes, placed
 * the way Cooja's Add-motes positioners place them:
 *   grid    columns, spacing     rows of `columns`, from (x, y)
 *   line    spacing              along x, from (x, y)
 *   circle  radius               evenly round (x, y)
 *   random  width, height        uniformly in the rectangle from (x, y)
 * The entry at cfg->nodes[first] has been parsed as one node; this copies
 * it into the rest and sets every position.  `id`, when given, is the
 * first node's and the rest follow it.  `random` draws from its own
 * generator, seeded from the config's seed and the entry's position in
 * the list, so it is the same on every load and never touches the
 * simulation's randomness.  The runtime and the YAML writer only ever see
 * the expanded nodes.  Returns the number of nodes made, or -1. */
static double get_num(const cJSON *o, const char *key, double dflt, int *have) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (have) *have = cJSON_IsNumber(v);
    return cJSON_IsNumber(v) ? v->valuedouble : dflt;
}

static uint64_t layout_rng(uint64_t *s) {     /* splitmix64 */
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* to the millimetre, and never -0 (which the YAML writer would print) */
static double milli(double v) { return round(v * 1000.0) / 1000.0 + 0.0; }

static int expand_layout(sim_normalized_config_t *cfg, const cJSON *item,
                         int first, int entry) {
    const cJSON *cnt = cJSON_GetObjectItemCaseSensitive(item, "count");
    const cJSON *lay = cJSON_GetObjectItemCaseSensitive(item, "layout");
    static const char *const params[] = { "columns", "spacing", "radius",
                                          "width", "height" };
    if (!cnt && !lay) {
        for (size_t i = 0; i < sizeof(params) / sizeof(params[0]); i++)
            if (cJSON_GetObjectItemCaseSensitive(item, params[i])) {
                fprintf(stderr, "sim_config: node entry %d: '%s' needs 'count' "
                        "and 'layout'\n", entry, params[i]);
                return -1;
            }
        return 1;
    }
    if (!cnt || !lay || !cJSON_IsString(lay) || !lay->valuestring) {
        fprintf(stderr, "sim_config: node entry %d: 'count' and 'layout' go "
                "together\n", entry);
        return -1;
    }
    /* Bounded as a double before any conversion: (int) of a value out of
     * int's range is undefined, and first + n could overflow. */
    if (!cJSON_IsNumber(cnt) || cnt->valuedouble < 1 ||
        cnt->valuedouble != floor(cnt->valuedouble)) {
        fprintf(stderr, "sim_config: node entry %d: count must be a whole number "
                ">= 1\n", entry);
        return -1;
    }
    if (cnt->valuedouble > (double)(MAX_SIM_NODES - first)) {
        fprintf(stderr, "sim_config: too many nodes (max %d)\n", MAX_SIM_NODES);
        return -1;
    }
    int n = (int)cnt->valuedouble;
    const char *kind = lay->valuestring;
    int have_columns, have_spacing, have_radius, have_width, have_height;
    double x0 = get_num(item, "x", 0.0, NULL), y0 = get_num(item, "y", 0.0, NULL);
    double columns = get_num(item, "columns", 0, &have_columns);
    double spacing = get_num(item, "spacing", 0, &have_spacing);
    double radius = get_num(item, "radius", 0, &have_radius);
    double width = get_num(item, "width", 0, &have_width);
    double height = get_num(item, "height", 0, &have_height);
    const char *need = NULL;
    if (strcmp(kind, "grid") == 0) {
        if (!have_columns || columns < 1 || columns > MAX_SIM_NODES ||
            columns != floor(columns))
            need = "columns (a whole number from 1 to the node limit)";
        else if (!have_spacing || spacing <= 0)
            need = "spacing (> 0)";
    } else if (strcmp(kind, "line") == 0) {
        if (!have_spacing || spacing <= 0) need = "spacing (> 0)";
    } else if (strcmp(kind, "circle") == 0) {
        if (!have_radius || radius <= 0) need = "radius (> 0)";
    } else if (strcmp(kind, "random") == 0) {
        if (!have_width || width <= 0 || !have_height || height <= 0)
            need = "width and height (> 0)";
    } else {
        fprintf(stderr, "sim_config: node entry %d: unknown layout '%s' (grid, "
                "line, circle, random)\n", entry, kind);
        return -1;
    }
    if (need) {
        fprintf(stderr, "sim_config: node entry %d: layout %s needs %s\n",
                entry, kind, need);
        return -1;
    }
    uint64_t rng = ((uint64_t)(uint32_t)cfg->seed << 32) ^ (uint64_t)entry;
    const double pi = 3.14159265358979323846;
    for (int k = 0; k < n; k++) {
        sim_node_config_t *d = &cfg->nodes[first + k];
        if (k > 0) *d = cfg->nodes[first];
        if (cfg->nodes[first].id > 0) d->id = cfg->nodes[first].id + k;
        double x, y;
        if (kind[0] == 'g') {
            int cols = (int)columns;
            x = x0 + (k % cols) * spacing;
            y = y0 + (k / cols) * spacing;
        } else if (kind[0] == 'l') {
            x = x0 + k * spacing;
            y = y0;
        } else if (kind[0] == 'c') {
            x = x0 + radius * cos(2.0 * pi * k / n);
            y = y0 + radius * sin(2.0 * pi * k / n);
        } else {
            x = x0 + width * ((double)(layout_rng(&rng) >> 11) / 9007199254740992.0);
            y = y0 + height * ((double)(layout_rng(&rng) >> 11) / 9007199254740992.0);
        }
        d->x = milli(x);
        d->y = milli(y);
        d->has_position = 1;
    }
    return n;
}

/* Config v2 (§8.2) JSON → normalized config.  Reuses the shared top-level
 * scalars, medium, test, and serial-socket parsing; the differences are the
 * `medium` key (vs v1 `radiomedium`), named `mote_types`, a `plugins` list,
 * and nodes that reference a mote-type by `type` name instead of inlining
 * `firmware`.  Resolution still goes through the firmware extension, so the
 * runtime is unchanged (the registry-by-name lookup is Phase 8). */
static int parse_v2(cJSON *root, sim_normalized_config_t *cfg) {
    /* Top-level scalars (same keys as v1) */
    cJSON *title = cJSON_GetObjectItemCaseSensitive(root, "title");
    if (cJSON_IsString(title) && title->valuestring)
        snprintf(cfg->title, sizeof(cfg->title), "%s", title->valuestring);
    parse_description(root, cfg);
    cJSON *timeout = cJSON_GetObjectItemCaseSensitive(root, "timeout_ms");
    if (cJSON_IsNumber(timeout)) cfg->timeout_ms = timeout->valueint;
    cJSON *seed = cJSON_GetObjectItemCaseSensitive(root, "seed");
    if (cJSON_IsNumber(seed)) cfg->seed = seed->valueint;
    cJSON *startup_delay = cJSON_GetObjectItemCaseSensitive(root, "startup_delay_ms");
    if (cJSON_IsNumber(startup_delay)) cfg->startup_delay_ms = startup_delay->valueint;
    cJSON *speed = cJSON_GetObjectItemCaseSensitive(root, "speed");
    if (cJSON_IsNumber(speed)) cfg->speed = speed->valuedouble;
    cfg->idle_skip = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "idle_skip"));

    /* v2 uses the "medium" key (v1 used "radiomedium") */
    parse_medium_object(cJSON_GetObjectItemCaseSensitive(root, "medium"), cfg);

    /* Named mote types: {name, kind, cpu, soc, board, firmware}.  Captured
     * for Phase 8; Phase 7 reads only firmware (+ writes the legacy
     * index-keyed table so TEST_ACTION_ADD stays index-compatible). */
    cJSON *mt_arr = cJSON_GetObjectItemCaseSensitive(root, "mote_types");
    if (cJSON_IsArray(mt_arr)) {
        int ti = 0;
        cJSON *mt_item;
        cJSON_ArrayForEach(mt_item, mt_arr) {
            if (ti >= SIM_MAX_MOTE_TYPES) {
                fprintf(stderr, "sim_config: too many mote types (max %d)\n",
                        SIM_MAX_MOTE_TYPES);
                return -1;
            }
            sim_mote_type_t *mt = &cfg->mote_types[ti];
            struct { const char *key; char *dst; size_t sz; } fields[] = {
                {"name", mt->name, sizeof(mt->name)},
                {"kind", mt->kind, sizeof(mt->kind)},
                {"cpu",  mt->cpu,  sizeof(mt->cpu)},
                {"soc",  mt->soc,  sizeof(mt->soc)},
                {"board", mt->board, sizeof(mt->board)},
                {"firmware", mt->firmware, sizeof(mt->firmware)},
                {"secure_firmware", mt->secure_firmware, sizeof(mt->secure_firmware)},
            };
            for (size_t fi = 0; fi < sizeof(fields)/sizeof(fields[0]); fi++) {
                cJSON *v = cJSON_GetObjectItemCaseSensitive(mt_item, fields[fi].key);
                if (cJSON_IsString(v) && v->valuestring)
                    snprintf(fields[fi].dst, fields[fi].sz, "%s", v->valuestring);
            }
            /* mirror into the legacy index-keyed table (TEST_ACTION_ADD) */
            snprintf(cfg->mote_type_firmware[ti], sizeof(cfg->mote_type_firmware[ti]),
                     "%s", mt->firmware);
            snprintf(cfg->mote_type_secure_firmware[ti],
                     sizeof(cfg->mote_type_secure_firmware[ti]), "%s", mt->secure_firmware);
            ti++;
        }
        cfg->mote_type_count = ti;
    }

    /* Plugins list (captured in Phase 7; consumed by Phase 9 — .so paths are
     * dlopen'd, "builtin:NAME" entries name a built-in service). */
    cJSON *plugins = cJSON_GetObjectItemCaseSensitive(root, "plugins");
    if (cJSON_IsArray(plugins)) {
        int pi = 0;
        cJSON *p;
        cJSON_ArrayForEach(p, plugins) {
            if (pi >= 16) break;
            if (cJSON_IsString(p) && p->valuestring) {
                int n = snprintf(cfg->plugins[pi], sizeof(cfg->plugins[pi]),
                                 "%s", p->valuestring);
                if (n < 0 || n >= (int)sizeof(cfg->plugins[pi])) {
                    /* Refuse a truncated path rather than dlopen the wrong
                     * file — blank the entry so the consumer skips it. */
                    fprintf(stderr, "config: plugin entry too long (>%d), "
                            "ignored: %s\n",
                            (int)sizeof(cfg->plugins[pi]) - 1, p->valuestring);
                    cfg->plugins[pi][0] = '\0';
                }
                pi++;
            }
        }
        cfg->plugin_count = pi;
    }

    /* energest: options for the energest plugin, passed through as JSON
     * (the plugin validates the contents and refuses what it does not know). */
    cJSON *energest = cJSON_GetObjectItemCaseSensitive(root, "energest");
    if (cJSON_IsObject(energest)) {
        char *js = cJSON_PrintUnformatted(energest);
        if (!js) return -1;
        int n = snprintf(cfg->energest_json, sizeof(cfg->energest_json), "%s", js);
        free(js);
        if (n < 0 || n >= (int)sizeof(cfg->energest_json)) {
            fprintf(stderr, "sim_config: the energest section is longer than %d bytes\n",
                    (int)sizeof(cfg->energest_json) - 1);
            memset(cfg->energest_json, 0, sizeof(cfg->energest_json));
            return -1;
        }
    }

    /* Overlay descriptors: files, resolved next to the config below. */
    cJSON *overlays = cJSON_GetObjectItemCaseSensitive(root, "overlays");
    if (cJSON_IsArray(overlays)) {
        int oi = 0;
        cJSON *p;
        cJSON_ArrayForEach(p, overlays) {
            if (!cJSON_IsString(p) || !p->valuestring) continue;
            if (oi >= SIM_CONFIG_MAX_OVERLAYS) {
                fprintf(stderr, "sim_config: more than %d overlays\n", SIM_CONFIG_MAX_OVERLAYS);
                return -1;
            }
            int n = snprintf(cfg->overlays[oi], sizeof(cfg->overlays[oi]), "%s", p->valuestring);
            if (n < 0 || n >= (int)sizeof(cfg->overlays[oi])) {
                fprintf(stderr, "sim_config: overlay path too long: %s\n", p->valuestring);
                return -1;
            }
            oi++;
        }
        cfg->overlay_count = oi;
    }

    /* Nodes: reference a mote-type by `type` name → resolve to firmware */
    cJSON *nodes = cJSON_GetObjectItemCaseSensitive(root, "nodes");
    if (!cJSON_IsArray(nodes)) {
        fprintf(stderr, "sim_config: 'nodes' array not found\n");
        return -1;
    }
    int count = 0, entry = 0;
    cJSON *node_item;
    cJSON_ArrayForEach(node_item, nodes) {
        if (count >= MAX_SIM_NODES) {
            fprintf(stderr, "sim_config: too many nodes (max %d)\n", MAX_SIM_NODES);
            return -1;
        }
        sim_node_config_t *n = &cfg->nodes[count];
        entry++;

        cJSON *type = cJSON_GetObjectItemCaseSensitive(node_item, "type");
        if (!cJSON_IsString(type) || !type->valuestring) {
            fprintf(stderr, "sim_config: node %d missing 'type'\n", count);
            return -1;
        }
        const sim_mote_type_t *mt = resolve_mote_type(cfg, type->valuestring);
        if (!mt) {
            fprintf(stderr, "sim_config: node %d references unknown mote type '%s'\n",
                    count, type->valuestring);
            return -1;
        }
        snprintf(n->type_name, sizeof(n->type_name), "%s", type->valuestring);
        snprintf(n->firmware, sizeof(n->firmware), "%s", mt->firmware);
        snprintf(n->secure_firmware, sizeof(n->secure_firmware), "%s", mt->secure_firmware);
        if (parse_node_name(node_item, n, count) != 0 ||
            parse_node_meta(node_item, n, count) != 0)
            return -1;

        cJSON *id = cJSON_GetObjectItemCaseSensitive(node_item, "id");
        n->id = cJSON_IsNumber(id) ? id->valueint : 0;  /* auto-assign */

        cJSON *xval = cJSON_GetObjectItemCaseSensitive(node_item, "x");
        cJSON *yval = cJSON_GetObjectItemCaseSensitive(node_item, "y");
        if (cJSON_IsNumber(xval) && cJSON_IsNumber(yval)) {
            n->x = xval->valuedouble;
            n->y = yval->valuedouble;
            n->has_position = 1;
        }

        cJSON *dev = cJSON_GetObjectItemCaseSensitive(node_item, "clock_deviation");
        n->clock_deviation = cJSON_IsNumber(dev) ? dev->valuedouble : 1.0;

        if (parse_node_peripherals(node_item, n, count) != 0)
            return -1;

        int made = expand_layout(cfg, node_item, count, entry);
        if (made < 0)
            return -1;
        count += made;
    }
    cfg->node_count = count;

    /* Test section (same schema as v1) */
    cJSON *test = cJSON_GetObjectItemCaseSensitive(root, "test");
    if (cJSON_IsObject(test) && parse_test(test, cfg) != 0)
        return -1;

    /* Serial socket (same schema as v1) */
    cJSON *ss = cJSON_GetObjectItemCaseSensitive(root, "serial_socket");
    if (cJSON_IsObject(ss)) {
        cfg->has_serial_socket = 1;
        cfg->serial_socket_port = 60001;
        cJSON *ss_port = cJSON_GetObjectItem(ss, "port");
        if (cJSON_IsNumber(ss_port)) cfg->serial_socket_port = ss_port->valueint;
        cJSON *ss_node = cJSON_GetObjectItem(ss, "node");
        if (cJSON_IsNumber(ss_node)) cfg->serial_socket_node = ss_node->valueint;
        cJSON *ss_cmd = cJSON_GetObjectItem(ss, "command");
        if (cJSON_IsString(ss_cmd) && ss_cmd->valuestring)
            snprintf(cfg->serial_socket_command, sizeof(cfg->serial_socket_command),
                     "%s", ss_cmd->valuestring);
    }

    return 0;
}

void sim_config_free(sim_normalized_config_t *cfg) {
    free(cfg->js_script_inline);
    cfg->js_script_inline = NULL;
}

int sim_config_is_file(const char *path) {
    const char *dot = strrchr(path, '.');
    return dot && (strcmp(dot, ".json") == 0 || strcmp(dot, ".yaml") == 0 ||
                   strcmp(dot, ".yml") == 0);
}

void sim_config_print(const sim_normalized_config_t *cfg) {
    if (cfg->title[0])
        printf("Config: %s\n", cfg->title);
    printf("  timeout_ms: %d\n", cfg->timeout_ms);
    if (cfg->seed)
        printf("  seed: %d\n", cfg->seed);
    if (cfg->startup_delay_ms > 0)
        printf("  startup_delay_ms: %d\n", cfg->startup_delay_ms);
    if (cfg->speed > 0)
        printf("  speed: %.1fx\n", cfg->speed);
    if (cfg->medium_type == 1) {
        printf("  radiomedium: UDGM\n");
        printf("    tx_range: %.1f m\n", cfg->tx_range);
        printf("    interference_range: %.1f m\n", cfg->interference_range);
        printf("    success_ratio_tx: %.2f\n", cfg->success_ratio_tx);
        printf("    success_ratio_rx: %.2f\n", cfg->success_ratio_rx);
    }
    printf("  nodes: %d\n", cfg->node_count);
    for (int i = 0; i < cfg->node_count; i++) {
        if (cfg->nodes[i].has_position) {
            printf("    [%d] id=%d pos=(%.1f, %.1f) firmware=%s\n",
                   i, cfg->nodes[i].id, cfg->nodes[i].x, cfg->nodes[i].y,
                   cfg->nodes[i].firmware);
        } else {
            printf("    [%d] id=%d firmware=%s\n",
                   i, cfg->nodes[i].id, cfg->nodes[i].firmware);
        }
    }
    if (cfg->has_test) {
        printf("  test: %d steps\n", cfg->test.step_count);
        for (int i = 0; i < cfg->test.step_count; i++) {
            const sim_test_step_t *s = &cfg->test.steps[i];
            printf("    [%d] wait \"%s\"", i, s->pattern);
            if (s->node >= 0)
                printf(" node=%d", s->node);
            if (s->count > 1)
                printf(" count=%d", s->count);
            if (s->timeout_ms > 0)
                printf(" timeout=%dms", s->timeout_ms);
            printf("\n");
        }
        if (cfg->test.fail_on_count > 0) {
            printf("  fail_on: ");
            for (int i = 0; i < cfg->test.fail_on_count; i++) {
                printf("\"%s\"%s", cfg->test.fail_on[i],
                       i < cfg->test.fail_on_count - 1 ? ", " : "");
            }
            printf("\n");
        }
        if (cfg->test.timeout_is_success)
            printf("  timeout_is_success: true\n");
        if (cfg->test.validator_count > 0) {
            if (cfg->test.metric_count)
                printf("  metrics: %d\n", cfg->test.metric_count);
            printf("  validators: %d\n", cfg->test.validator_count);
            for (int i = 0; i < cfg->test.validator_count; i++) {
                const sim_test_validator_t *v = &cfg->test.validators[i];
                printf("    [%d] \"%s\" min_count=%d", i, v->pattern, v->min_count);
                if (v->node >= 0)
                    printf(" node=%d", v->node);
                printf("\n");
            }
        }
        if (cfg->test.action_count > 0) {
            printf("  actions: %d\n", cfg->test.action_count);
            for (int i = 0; i < cfg->test.action_count; i++) {
                const sim_test_action_t *a = &cfg->test.actions[i];
                if (a->type == TEST_ACTION_MOVE)
                    printf("    [%d] at %lld ms: move node %d to (%.1f, %.1f)\n",
                           i, (long long)a->at_ms, a->node, a->x, a->y);
                else if (a->type == TEST_ACTION_SEND)
                    printf("    [%d] at %lld ms: send node %d \"%s\"\n",
                           i, (long long)a->at_ms, a->node, a->data);
                else if (a->type == TEST_ACTION_REMOVE)
                    printf("    [%d] at %lld ms: remove node %d\n",
                           i, (long long)a->at_ms, a->node);
                else if (a->type == TEST_ACTION_ADD)
                    printf("    [%d] at %lld ms: add node %d\n",
                           i, (long long)a->at_ms, a->node);
                else if (a->type == TEST_ACTION_SEND_ALL)
                    printf("    [%d] at %lld ms: send_all \"%s\"\n",
                           i, (long long)a->at_ms, a->data);
            }
        }
    }
    if (cfg->has_serial_socket) {
        printf("  serial_socket: port=%d node=%d\n",
               cfg->serial_socket_port, cfg->serial_socket_node);
        if (cfg->serial_socket_command[0])
            printf("    command: %s\n", cfg->serial_socket_command);
    }
}
