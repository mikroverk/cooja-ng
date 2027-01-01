/*
 * Simulation configuration loader — YAML (primary) or JSON.
 *
 *   version: 2
 *   title: RPL-UDP test
 *   timeout_ms: 60000
 *   seed: 123456
 *   mote_types:
 *     - { name: server, firmware: firmware/cooja/udp-server.cooja }
 *     - { name: client, firmware: firmware/cooja/udp-client.cooja }
 *     # TrustZone-M split image: the Secure-world ELF is loaded first
 *     - { name: tz, firmware: ns.nrf54l15-xiao, secure_firmware: s.nrf54l15-xiao }
 *   nodes:
 *     - { type: server, id: 1, x: 0.0, y: 0.0 }
 *     - { type: client, id: 2, x: 30.0, y: 0.0 }
 *
 * The file extension selects the parser (.yaml/.yml → libyaml, .json →
 * cJSON); both produce the same tree, which one schema validator checks
 * (unknown/duplicate keys and wrong types are errors — never silently
 * ignored) and one per-version parser (v1/v2) turns into
 * sim_normalized_config_t.  The runtime consumes only that struct.
 * Node platform is auto-detected from the firmware extension.
 */
#ifndef SIM_CONFIG_H
#define SIM_CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "sim_limits.h"
#define MAX_SIM_NODES SIM_MAX_NODES
#define MAX_TEST_STEPS 32
#define MAX_FAIL_PATTERNS 8
#define MAX_TEST_ACTIONS 64
#define MAX_TEST_VALIDATORS 8
#define MAX_TEST_METRICS 8

typedef struct {
    char pattern[256];
    int  node;          /* -1 = any */
    int  count;         /* default 1 */
    int  timeout_ms;    /* 0 = use global */
} sim_test_step_t;

typedef enum {
    TEST_ACTION_MOVE = 1,
    TEST_ACTION_SEND = 2,
    TEST_ACTION_REMOVE = 3,
    TEST_ACTION_ADD = 4,
    TEST_ACTION_SEND_ALL = 5,
} test_action_type_t;

typedef struct {
    char pattern[256];
    int  min_count;    /* minimum matches required at end of test */
    int  node;         /* -1 = any */
} sim_test_validator_t;

/* A log-convention metric (agent-sim M4): computed over console lines by the
 * metrics service and written to a run directory's result.json.  Patterns
 * are POSIX extended regexes; capture group 1 is the sequence number, group 2
 * (optional) the source string a receiver prints.  `identity` is matched
 * against every node's own lines; a source string that ends with one of a
 * node's identity captures names that node (Contiki-NG prints its link-local
 * address at boot and global addresses share the interface identifier). */
typedef struct {
    char name[32];          /* key under result.json "metrics" */
    char kind[16];          /* "sequence" | "latency" */
    int  node;              /* receiving node, -1 = any (reported per node) */
    char pattern[256];      /* receive line */
    int  send_node;         /* latency: sending node, -1 = any */
    char send_pattern[256]; /* latency: send line, group 1 = sequence */
    char identity[256];     /* "" = the Contiki-NG default */
} sim_test_metric_t;

typedef struct {
    test_action_type_t type;
    int64_t at_ms;
    int     node;       /* node ID */
    int     mote_type;  /* mote type index (for generateMote) */
    double  x, y;       /* for move */
    char    data[256];  /* for send */
} sim_test_action_t;

typedef struct {
    char description[256];   /* free text, round-tripped by the writer */

    int step_count;
    sim_test_step_t steps[MAX_TEST_STEPS];

    /* fail_on: patterns that cause immediate test failure */
    int fail_on_count;
    char fail_on[MAX_FAIL_PATTERNS][256];

    /* timeout_is_success: reaching timeout without failure = PASS */
    int timeout_is_success;

    /* timed actions (move, send) */
    int action_count;
    sim_test_action_t actions[MAX_TEST_ACTIONS];

    /* end-of-test validators: pattern counters checked at timeout */
    int validator_count;
    sim_test_validator_t validators[MAX_TEST_VALIDATORS];

    /* log-convention metrics for result.json (--run-dir) */
    int metric_count;
    sim_test_metric_t metrics[MAX_TEST_METRICS];
} sim_test_config_t;

/* One off-SoC SPI chip on a node ("peripherals" list entry).  Today only
 * the nRF54L15 SoC consumes these; other boards report and ignore them. */
#define MAX_NODE_PERIPHERALS 4
typedef struct {
    char chip[16];   /* "mx25r6435f", "enc28j60", ... */
    int  spim;       /* SPIM instance id: 0 (SPIM00), 22, 30 */
    int  cs_port;    /* chip-select GPIO, "P<port>.<pin>" in the file */
    int  cs_pin;
} sim_peripheral_config_t;

/* More mote types than this is a load error, not a silent truncation. */
#define SIM_MAX_MOTE_TYPES 16

typedef struct {
    char firmware[256];
    /* TrustZone-M split image: the Secure-world ELF loaded into the same
     * node before `firmware` (the Non-secure world). "" = single image. */
    char secure_firmware[256];
    int  id;         /* 0 = auto-assign */
    double x, y;     /* position in meters */
    int  has_position; /* true if x,y specified in JSON */
    double clock_deviation; /* 1.0 = normal, <1.0 = slower (Cooja MspClock deviation) */
    char type_name[64]; /* v2: the named mote-type this node uses ("" for v1) */
    char name[48];      /* display name for the web UI ("" = none) */
    /* "meta": free-form facts for the web UI's node card (OS, role, ...),
     * as a compact JSON object of strings and numbers ("" = none).  The
     * runtime never reads it; it is passed on as is. */
    char meta[512];
    /* "peripherals": absent → board defaults; present (even empty) →
     * exactly this list replaces the defaults. */
    int  has_peripherals;
    int  peripheral_count;
    sim_peripheral_config_t peripherals[MAX_NODE_PERIPHERALS];
} sim_node_config_t;

/* v2 named mote type (config v2 §8.2).  In Phase 7 only `firmware` drives
 * the runtime (board resolved from its extension as in v1); name/kind/cpu/
 * soc/board are captured for the Phase 8 static registry. */
typedef struct {
    char name[64];
    char kind[32];      /* "emulated-elf" | "native-cooja" | "js-app" */
    char cpu[32];       /* "msp430" | "armv7m" | ...                  */
    char soc[32];       /* "msp430f1611" | "cc2538" | ...             */
    char board[32];     /* "sky" | "zoul-firefly" | "cc2538dk" | ...  */
    char firmware[256];
    char secure_firmware[256];  /* TrustZone-M Secure-world ELF, or "" */
} sim_mote_type_t;

typedef struct {
    int  version;      /* config schema version: 1 (legacy) or 2 (M41+) */
    char title[128];
    char description[512];  /* free text ("description" or legacy "note") */
    int  timeout_ms;   /* default 20000 */
    int  seed;         /* 0 = not set */
    int  node_count;
    sim_node_config_t nodes[MAX_SIM_NODES];

    /* Radio medium (0=NONE, 1=UDGM).  medium_name is the config "type" string
     * verbatim (Phase 11) — built-ins resolve via medium_type, a custom name
     * (a registered/plugin medium) resolves through the registry post-load. */
    int    medium_type;
    char   medium_name[32];
    double tx_range;             /* default 50.0 */
    double interference_range;   /* default 100.0 */
    double success_ratio_tx;     /* default 1.0 */
    double success_ratio_rx;     /* default 1.0 */

    /* Startup delay spread: each node gets a random delay in [0, startup_delay_ms) */
    int startup_delay_ms;   /* 0 = no stagger (default) */

    /* Simulation speed multiplier for real-time pacing (UI mode) */
    double speed;           /* 0 = default (10x), e.g. 1.0 = real-time, 100.0 = 100x */

    /* idle_skip: true — ARM nodes may skip proven idle-loop iterations
     * (docs/idle-skip.md).  Off by default; the run's output is the same
     * either way, only its wall time differs. */
    bool idle_skip;

    /* Test scripting */
    int has_test;
    sim_test_config_t test;

    /* JavaScript test script (alternative to JSON test steps) */
    int has_js_script;
    char js_script_path[512];       /* path to .js file */
    char *js_script_inline;         /* inline script (malloc'd, or NULL) */

    /* The first file the config names that was found only relative to the
     * current directory, not to the config's ("" = none).  cngsim warns
     * about it: such a setup breaks when it is run from somewhere else. */
    char cwd_fallback[256];
    /* The first file found only in the last-lookup directory (below),
     * as the config named it ("" = none). */
    char bundled_fallback[256];

    /* The files the config named relative to its own directory, as the
     * absolute paths they were resolved to (or as written, for a config in
     * the current directory, whose paths are kept).  The writer names these
     * relative to the directory it writes for, so a saved setup keeps the
     * user's paths relative instead of turning them into this host's. */
    /* Every file a config can name: two per node (v1), two per mote type,
     * and the JS script.  Sized from the limits, so none goes unnoted. */
#define SIM_CONFIG_MAX_REL_PATHS (2 * MAX_SIM_NODES + 2 * SIM_MAX_MOTE_TYPES + 1 + 8)
    char rel_paths[SIM_CONFIG_MAX_REL_PATHS][256];
    int  rel_path_count;

    /* Mote types (for getMoteTypes()[index] mapping).  The legacy
     * index-keyed firmware table is read by TEST_ACTION_ADD at runtime; the
     * v2 parser writes both it and the richer mote_types[] table below. */
    int mote_type_count;
    char mote_type_firmware[SIM_MAX_MOTE_TYPES][256]; /* firmware path per type index */
    char mote_type_secure_firmware[SIM_MAX_MOTE_TYPES][256]; /* TZ Secure-world ELF per type index ("" = none) */
    sim_mote_type_t mote_types[SIM_MAX_MOTE_TYPES];   /* v2 named mote types (M42)       */

    /* v2 plugin/service names (captured for Phase 8 register-by-name;
     * inert in Phase 7).  e.g. "builtin:timeline", "builtin:pcap". */
    int  plugin_count;
    char plugins[16][48];

    /* v2 `energest:` section (the energest plugin's options, docs/energest.md),
     * kept as compact JSON for the plugin to read; "" = absent.  Inline so a
     * loaded config stays one flat value (the round trip compares bitwise). */
#define SIM_CONFIG_ENERGEST_MAX 4096
    char energest_json[SIM_CONFIG_ENERGEST_MAX];

    /* v2 overlay descriptors (docs/design/overlay-descriptors.md): files,
     * found next to the config like firmware is. */
#define SIM_CONFIG_MAX_OVERLAYS 8
    int  overlay_count;
    char overlays[SIM_CONFIG_MAX_OVERLAYS][512];

    /* Serial socket server (for border-router tests) */
    int  has_serial_socket;
    int  serial_socket_port;        /* TCP port (default 60001) */
    int  serial_socket_node;        /* node ID to bridge serial to */
    char serial_socket_command[1024]; /* external command to run after socket ready */
} sim_normalized_config_t;

/* The single normalized config struct both the v1 and v2 JSON parsers
 * populate; the runtime consumes only this, never the raw JSON layout
 * (§8.3).  Phase 7 renamed it from sim_config_t. */

/* Load a config file — .yaml/.yml or .json, v1 or v2 (dispatched on the
 * top-level "version" key).  Returns 0 on success, -1 on error (diagnostic
 * already printed).  Any unknown key, duplicate key, wrong-typed value or
 * unsupported YAML feature is an error: a config that loads is one whose
 * every field was understood. */
int  sim_config_load(sim_normalized_config_t *cfg, const char *path);

/* Release what a loaded config owns (the inline JS script). */
void sim_config_free(sim_normalized_config_t *cfg);

/* True if `path` has a config extension (.yaml / .yml / .json) — how the
 * runner tells a config argument from a firmware argument. */
int  sim_config_is_file(const char *path);

/* A directory a relative file path is looked up in last, after the
 * config's directory and the current one (NULL = none, the default).
 * cngsim sets its bundled examples/ directory, so a copied example still
 * finds the firmware it names as ../firmware/...  A file found there is
 * kept as an absolute path, like the bundled firmware `cngsim new` names. */
void sim_config_set_last_lookup_dir(const char *dir);

/* Write the config as canonical v2 YAML: stable key order, comments where
 * they help, the JS script as a literal block.  `header` (may be NULL) is
 * emitted as leading comment lines — the writer is used to save a running
 * simulation's setup, so it says where the file came from.  A v1 config is
 * lifted to v2 (mote types synthesized from the distinct firmware paths,
 * preserving the order of any existing mote_types so getMoteTypes()[i]
 * indices survive).  A file the config named relative to its own
 * directory is written relative to `rel_dir` (normally the output file's
 * directory), or absolute if the two share nothing below "/"; every other
 * path is written as stored.  `rel_dir` NULL writes every path as stored.
 * Returns 0 on success. */
int  sim_config_write_yaml(const sim_normalized_config_t *cfg, FILE *out,
                           const char *header, const char *rel_dir);

/* Print config summary to stdout. */
void sim_config_print(const sim_normalized_config_t *cfg);

#endif /* SIM_CONFIG_H */
