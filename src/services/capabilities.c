/*
 * Implementation of the capabilities document — see
 * include/sim/capabilities.h.
 */
#include "capabilities.h"
#include "csim_version.h"
#include "run_dir.h"         /* RUN_DIR_PROTOCOL */
#include "sim_board.h"
#include "sim_registry.h"
#include "sim_service.h"
#include "radio_medium.h"

#include <string.h>

static const char *const k_node = "{\"type\":\"integer\",\"minimum\":1}";

static void put_action(FILE *out, const char *name, const char *desc,
                       const char *required, const char *props, int last) {
    fprintf(out, "    \"%s\": {\n      \"description\": \"%s\",\n"
                 "      \"schema\": {\"type\":\"object\",\"required\":[%s],"
                 "\"properties\":{%s}}\n    }%s\n",
            name, desc, required, props, last ? "" : ",");
}

int csim_print_capabilities(FILE *out) {
    static sim_registry_t reg;
    memset(&reg, 0, sizeof(reg));
    csim_register_builtin_platforms(&reg);
    csim_register_builtin_mote_types(&reg);
    csim_register_builtin_media(&reg);
    csim_register_builtin_services(&reg);

    fprintf(out, "{\n  \"protocol\": \"%s\",\n  \"simulator\": \"cooja-ng\",\n"
                 "  \"version\": \"%s\",\n", RUN_DIR_PROTOCOL, CSIM_VERSION);
    extern const char csim_commit[];   /* build/csim_commit.c */
    if (csim_commit[0])
        fprintf(out, "  \"commit\": \"%s\",\n", csim_commit);

    /* Boards, by registry name; native and JS motes have none and go by
     * their firmware extension. */
    fputs("  \"targets\": [", out);
    const char *seen[64];
    int nseen = 0;
    for (int i = 0; i < reg.board_count && nseen < 64; i++) {
        const sim_board_desc_t *b = &reg.boards[i];
        const char *name = b->name ? b->name
                         : (b->extension && b->extension[0] == '.') ? b->extension + 1
                         : b->extension;
        if (!name) continue;
        int dup = 0;   /* one board, several firmware extensions */
        for (int k = 0; k < nseen; k++)
            if (strcmp(seen[k], name) == 0) dup = 1;
        if (dup) continue;
        fprintf(out, "%s\"%s\"", nseen ? ", " : "", name);
        seen[nseen++] = name;
    }
    fputs("],\n", out);

    /* The batch runner answers this one request; sessions are a later
     * milestone and are not advertised before they exist. */
    fputs("  \"operations\": [\"capabilities\"],\n", out);

    char props[256];
    fputs("  \"actions\": {\n", out);
    snprintf(props, sizeof(props),
             "\"node\":%s,\"x\":{\"type\":\"number\"},\"y\":{\"type\":\"number\"}", k_node);
    put_action(out, "move", "set a node's position (metres)",
               "\"node\",\"x\",\"y\"", props, 0);
    snprintf(props, sizeof(props), "\"node\":%s,\"data\":{\"type\":\"string\"}", k_node);
    put_action(out, "send", "bytes into a node's console input",
               "\"node\",\"data\"", props, 0);
    put_action(out, "send_all", "bytes into every active node's console input",
               "\"data\"", "\"data\":{\"type\":\"string\"}", 0);
    snprintf(props, sizeof(props), "\"node\":%s", k_node);
    put_action(out, "remove", "stop stepping a node", "\"node\"", props, 0);
    put_action(out, "add", "re-add a node by rebooting it at the current time",
               "\"node\"", props, 1);
    fputs("  },\n", out);

    /* Exactly the event types json_export_service writes. */
    fputs("  \"observations\": [\"log\", \"tx\", \"radio\", \"cpu\", \"led\", "
          "\"interference\", \"mote_added\", \"mote_removed\", \"action\"],\n", out);
    /* The JSON test vocabulary in the protocol's spelling: steps and
     * validators are log_contains, fail_on is no_event over log lines. */
    fputs("  \"conditions\": [\"log_contains\", \"no_event\"],\n", out);
    /* Exactly what json_export_write_metrics() puts in result.json. */
    fputs("  \"metrics\": {\n"
          "    \"radio_time_in_state\": { \"unit\": \"ns\", \"definition\": \"per node, nanoseconds in off/on/tx/rx summed from the run's radio events\" },\n"
          "    \"cpu_time_in_state\": { \"unit\": \"ns\", \"definition\": \"per node, nanoseconds in active/lpm0..lpm4/sleep summed from the run's cpu transitions\" },\n"
          "    \"radio_duty_cycle\": { \"unit\": \"ratio\", \"definition\": \"per node, (on+tx+rx)/(off+on+tx+rx) from radio_time_in_state\" },\n"
          "    \"sequence\": { \"unit\": \"count\", \"definition\": \"a scenario metric (test.metrics, kind sequence): per receiving node and source, received/lost/reordered/max_seq/last_gap_seq/pdr from the sequence numbers a regex captures on console lines, counted as the upstream Cooja scripts do; named by the scenario\" },\n"
          "    \"latency\": { \"unit\": \"ns\", \"definition\": \"a scenario metric (test.metrics, kind latency): per receiving and sending node, send lines paired with receive lines by sequence number; matched/sent/pdr and min/p50/p95/max/mean of receive minus send line time; named by the scenario\" }\n"
          "  },\n"
          "  \"seeds\": { \"flag\": \"--seeds 1,2,3 | 1-5\", \"aggregate\": \"aggregate.json\", "
          "\"definition\": \"one run per seed in its own process and run directory under --run-dir; the aggregate's verdict is pass only when every seed passed, its exit code the first failing seed's, and every numeric metric leaf becomes mean/min/max/per_seed\" },\n", out);

    fputs("  \"media\": [", out);
    for (int i = 0; i < reg.media_count; i++)
        fprintf(out, "%s\"%s\"", i ? ", " : "", reg.media[i]->name);
    fputs("],\n  \"services\": [", out);
    for (int i = 0; i < reg.service_count; i++)
        fprintf(out, "%s\"%s\"", i ? ", " : "", reg.services[i]->name);
    fputs("],\n", out);

    fputs("  \"determinism\": {\n    \"deterministic\": true,\n    \"seedable\": true,\n"
          "    \"breaks_with\": [\"--ui\", \"--shell\", \"--speed\", \"--realtime\", "
          "\"--renode\", \"serial_socket\"],\n"
          "    \"derivation\": \"one seed (config `seed`, or --seed); startup delays and "
          "medium success draws are taken from it\"\n  },\n", out);
    fputs("  \"limitations\": {\n    \"stubs\": [],\n    \"unmodelled\": [\n"
          "      \"udgm: no capture effect, no path loss inside tx_range\"\n    ],\n"
          "    \"notes\": [\n"
          "      \"tx is recorded when the frame completes, stamped with its start; there is no rx event yet\",\n"
          "      \"radio state is stamped at the chip's state change from the core's cycle clock on CC2420, CC2538, nRF52840 and nRF54L15; led states are sampled once per scheduler slice\",\n"
          "      \"cpu transitions are summed into cpu_time_in_state on every run but written as events only with --cpu-events\",\n"
          "      \"send_all is recorded as one action without a node\"\n"
          "    ]\n  }\n}\n", out);
    return 0;
}
