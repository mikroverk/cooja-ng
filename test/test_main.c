/*
 * MSP430 + ARM C Emulator — Test harness entry point
 *
 * Usage:
 *   ./test_runner correctness [-v]         Run MSP430 correctness tests
 *   ./test_runner bench                    Run MSP430 performance benchmarks
 *   ./test_runner firmware [-v]            Run MSP430 firmware tests
 *   ./test_runner multinode [opts]         Run MSP430 multi-node radio test
 *   ./test_runner arm-correctness [-v]     Run ARM correctness tests
 *   ./test_runner arm-firmware [-v]        Run ARM firmware tests
 *   ./test_runner arm-multinode [opts]     Run ARM multi-node radio test
 *   ./test_runner zoul-firefly-multinode [opts]
 *                                          Run Zolertia Firefly multi-node test
 *                                          (CC1200 sub-GHz radio path)
 *   ./test_runner nrf52840-dongle-multinode [opts]
 *                                          Run nRF52840 USB Dongle multi-node test
 *                                          (on-chip 2.4 GHz radio path)
 *   ./test_runner nrf52840-dk-multinode [opts]
 *                                          Run nRF52840 Development Kit multi-node test
 *   ./test_runner mixed-multinode [opts]   Run mixed MSP430+ARM multi-node test
 *   ./test_runner all [-v]                 Run all (except multinode)
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "csim_version.h"
#include "arm_cpu.h"
#include "arm_platform.h"
#include "arm_elf.h"

/* TrustZone split-image boot (tz-boot mode): capture UART and flag the
 * secure->non-secure handoff and the SG-veneer round-trip. */
static int tz_boot_saw_ns = 0;      /* "Non-secure world" printed */
static int tz_boot_saw_secret = 0;  /* "sec ret" printed (SG round-trip) */
static char tz_boot_line[256];
static int tz_boot_linepos = 0;
static void tz_boot_tx(void *user_data, uint8_t byte) {
    (void)user_data;
    if (byte == '\n' || tz_boot_linepos == sizeof(tz_boot_line) - 1) {
        tz_boot_line[tz_boot_linepos] = '\0';
        if (tz_boot_linepos > 0) printf("  FW: %s\n", tz_boot_line);
        if (strstr(tz_boot_line, "Non-secure world")) tz_boot_saw_ns = 1;
        if (strstr(tz_boot_line, "sec ret"))          tz_boot_saw_secret = 1;
        tz_boot_linepos = 0;
    } else if (byte != '\r') {
        tz_boot_line[tz_boot_linepos++] = (char)byte;
    }
}

/* MSP430 test functions */
extern int run_correctness_tests(int verbose);
extern int run_benchmarks(void);
extern int run_firmware_tests(int verbose);

/* ARM test functions */
extern int run_arm_correctness_tests(int verbose);
extern int run_arm_benchmarks(void);
extern int run_arm_decode_tests(int verbose);
extern int run_arm_jit_tests(int verbose);
extern int run_arm_idle_tests(int verbose);
extern int run_config_convert(int argc, char **argv);
extern int run_config_roundtrip(int argc, char **argv);
extern int run_config_reject(int argc, char **argv);
extern int run_config_depth(int argc, char **argv);
extern int run_config_node_limit(int argc, char **argv);
extern int run_arm_firmware_tests(int verbose);

/* Mixed-platform test (handles MSP430, ARM, and native nodes) */
extern int run_mixed_multinode_test(int argc, char **argv);
extern int csim_print_capabilities(FILE *out);

/* A simulation run reports *what* failed through its exit code (0 pass,
 * 1 assertion, 2 invalid request/config, 6 wall timeout, 7 cancelled —
 * docs/shell.md "Exit codes"); a run that never starts (a config that
 * does not load, a bad flag value, an unknown option, a missing --script
 * file) is 2.  Unit-test modes only count failures, so keep the first
 * simulation code and return it from main. */
static int g_sim_exit_code = 0;
static int run_sim(int argc, char **argv) {
    int rc = run_mixed_multinode_test(argc, argv);
    if (rc != 0 && g_sim_exit_code == 0) g_sim_exit_code = rc;
    return rc != 0 ? 1 : 0;
}

/* Timeline unit tests */
extern int run_timeline_tests(int verbose);
extern int run_cbor_json_tests(int verbose);

/* Mock sim_host_t unit tests */
extern int run_mock_host_tests(int verbose);

/* CC1200 chip-driver mock-host unit tests (L−1) */
extern int run_cc1200_tests(int verbose);

/* nRF54L15 SPIM peripheral model unit tests (mock host, no CPU) */
extern int run_nrf54l15_spim_tests(int verbose);

/* MX25R6435F flash chip-driver mock-host unit tests */
extern int run_mx25r6435f_tests(int verbose);

/* ENC28J60 Ethernet controller chip-driver mock-host unit tests */
extern int run_enc28j60_tests(int verbose);

/* radio_medium_t unit tests (pure C, no CPU) */
extern int run_radio_medium_tests(int verbose);

/* CC2538 RF core: auto-ACK timing and source matching (CPU parked) */
extern int run_cc2538_rfcore_tests(int verbose);
extern int run_nrf52840_radio_tests(int verbose);

/* sim_radio_bus unit tests (Phase 5 guardrail, no CPU) */
extern int run_radio_bus_tests(int verbose);

/* sim_event_queue_t unit tests (the kernel heap, no CPU) */
extern int run_event_queue_tests(int verbose);

/* Renode co-simulation unit tests (codec + device window + mock master) */
extern int run_renode_cosim_tests(int verbose);

/* Shell parser + script-engine unit tests (mock sim_control bundle) */
extern int run_shell_tests(int verbose);

/* Firmware-variable reads, canvas layers, the rpl overlay's packet source */
extern int run_fwvar_tests(int verbose);
/* The energest engine on hand-made event streams */
extern int run_energest_tests(int verbose);

/* Every mode main() dispatches on.  An argument that is none of these used
 * to fall through every comparison and exit 0 having run nothing. */
static const char *const modes[] = {
    "all", "arm-bench", "arm-correctness", "arm-decode", "arm-firmware",
    "arm-idle", "arm-jit", "arm-multinode", "bench", "cbor-json", "cc1200-mock-host",
    "cc2538-rfcore", "nrf52840-radio",
    "config-convert", "config-depth", "config-node-limit", "config-reject", "config-roundtrip",
    "correctness", "enc28j60-mock-host", "energest", "event-queue", "firmware", "fwvar",
    "mixed-multinode", "mock-host", "multinode", "mx25r6435f-mock-host",
    "nrf52840-dk-multinode", "nrf52840-dongle-multinode",
    "nrf54l15-dk-multinode", "nrf54l15-spim", "radio-bus", "radio-medium",
    "renode-cosim", "shell", "test", "timeline", "tz-boot",
    "zoul-firefly-multinode",
};

static int known_mode(const char *mode) {
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
        if (strcmp(mode, modes[i]) == 0) return 1;
    return 0;
}

static void usage(FILE *f, const char *prog) {
    fprintf(f, "Usage: %s <mode> [-v]\n", prog);
    fprintf(f, "(for running simulations, cngsim is the friendlier command: cngsim help)\n\n");
    fprintf(f, "Simulate:     test <config.yaml|json | firmware...> [options]   (mixed-multinode: the same)\n");
    fprintf(f, "              -t MS  -n N  -d MS  --seed N  -v  -q  --save-config OUT.yaml  --board NAME|FILE=NAME\n");
    fprintf(f, "              --run-dir DIR [--overwrite] [--cpu-events] [--seeds 1,2,3|1-5]   agent evidence (docs/design/agent-plan.md)\n");
    fprintf(f, "              --ui [PORT]  --ui-bind ADDR  --ui-edit  --ui-record FILE  --paused  --speed N|max|realtime\n");
    fprintf(f, "              --shell  --script FILE  --wall-timeout DUR  --gdb [NODE:]PORT  --gdb-wait\n");
    fprintf(f, "              --pcap FILE  --plugin LIB.so  --renode [ADDR:MAIN:ASYNC]  --renode-freq HZ\n");
    fprintf(f, "              --idle-skip | --no-idle-skip   (ARM idle-loop skipping; docs/idle-skip.md)\n");
    fprintf(f, "              (docs/shell.md, docs/test-format.md)\n");
    fprintf(f, "MSP430:       correctness, bench, firmware, multinode\n");
    fprintf(f, "ARM:          arm-correctness, arm-decode, arm-jit, arm-idle, arm-bench, arm-firmware, arm-multinode,\n");
    fprintf(f, "              zoul-firefly-multinode, nrf52840-dongle-multinode, nrf52840-dk-multinode,\n");
    fprintf(f, "              nrf54l15-dk-multinode, tz-boot\n");
    fprintf(f, "Chips:        cc1200-mock-host, cc2538-rfcore, nrf52840-radio, mx25r6435f-mock-host, enc28j60-mock-host, nrf54l15-spim, mock-host\n");
    fprintf(f, "Kernel:       radio-medium, radio-bus, event-queue, timeline, cbor-json, renode-cosim, shell, fwvar, energest\n");
    fprintf(f, "Config:       config-convert <in> <out.yaml> | config-roundtrip <config...> |\n");
    fprintf(f, "              config-reject <config...> | config-depth | config-node-limit\n");
    fprintf(f, "Combined:     all\n");
    fprintf(f, "Exit codes:   0 pass, 1 assertion, 2 invalid request, 6 wall timeout, 7 cancelled\n");
}

/* How this process was started, for a mode that re-runs itself (--seeds): the
 * program and the mode word; the runner's own argv begins after the mode
 * (defined in test_mixed_multinode.c, set here). */
extern const char *csim_program_path;
extern const char *csim_program_mode;

int main(int argc, char **argv) {
    if (argc > 0 && argv[0] && argv[0][0]) csim_program_path = argv[0];
    int verbose = 0;

    /* --version / -V: print version and exit (before anything else). */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-V") == 0) {
            printf("%s %s\n", CSIM_NAME, CSIM_VERSION);
            return 0;
        }
    }

    /* Check for -v flag */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "-verbose") == 0) {
            verbose = 1;
        }
    }

    if (argc < 2) {
        usage(stderr, argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0 ||
        strcmp(argv[1], "help") == 0) {
        usage(stdout, argv[0]);
        return 0;
    }
    if (!known_mode(argv[1])) {
        fprintf(stderr, "%s: unknown mode '%s'\n\n", argv[0], argv[1]);
        usage(stderr, argv[0]);
        return 2;
    }

    const char *mode = argv[1];
    csim_program_mode = mode;
    int failures = 0;

    if (strcmp(mode, "correctness") == 0 || strcmp(mode, "all") == 0) {
        failures += run_correctness_tests(verbose);
    }

    if (strcmp(mode, "bench") == 0 || strcmp(mode, "all") == 0) {
        run_benchmarks();
    }

    if (strcmp(mode, "firmware") == 0 || strcmp(mode, "all") == 0) {
        failures += run_firmware_tests(verbose);
    }

    if (strcmp(mode, "multinode") == 0) {
        /* Route to mixed-multinode with default MSP430/Sky firmware */
        int extra_argc = argc - 2;
        char **extra_argv = argv + 2;

        /* If no firmware specified, provide default MSP430 firmware.
         * Skip values belonging to -t and -n flags. */
        int has_firmware = 0;
        for (int i = 0; i < extra_argc; i++) {
            if ((strcmp(extra_argv[i], "-t") == 0 ||
                 strcmp(extra_argv[i], "-n") == 0) && i + 1 < extra_argc) {
                i++;  /* skip the value */
            } else if (extra_argv[i][0] != '-') {
                has_firmware = 1; break;
            }
        }
        if (!has_firmware) {
            /* Build new argv with default firmware prepended */
            int new_argc = extra_argc + 1;
            char **new_argv = malloc((new_argc + 1) * sizeof(char *));
            new_argv[0] = (char *)"firmware/sky/nullnet-broadcast.sky";
            for (int i = 0; i < extra_argc; i++)
                new_argv[i + 1] = extra_argv[i];
            new_argv[new_argc] = NULL;
            failures += run_sim(new_argc, new_argv);
            free(new_argv);
        } else {
            failures += run_sim(extra_argc, extra_argv);
        }
    }

    /* ARM modes */
    if (strcmp(mode, "arm-decode") == 0 || strcmp(mode, "all") == 0) {
        failures += run_arm_decode_tests(verbose);
    }

    if (strcmp(mode, "arm-jit") == 0 || strcmp(mode, "all") == 0) {
        failures += run_arm_jit_tests(verbose);
    }

    if (strcmp(mode, "arm-idle") == 0 || strcmp(mode, "all") == 0) {
        failures += run_arm_idle_tests(verbose);
    }

    if (strcmp(mode, "arm-bench") == 0) {
        failures += run_arm_benchmarks();
    }

    if (strcmp(mode, "arm-correctness") == 0 || strcmp(mode, "all") == 0) {
        failures += run_arm_correctness_tests(verbose);
    }

    if (strcmp(mode, "arm-firmware") == 0) {
        failures += run_arm_firmware_tests(verbose);
    }

    if (strcmp(mode, "arm-multinode") == 0) {
        /* Route to mixed-multinode (ARM firmware auto-detected by extension) */
        failures += run_sim(argc - 2, argv + 2);
    }

    /* Zolertia Firefly multinode wrapper.  Behaves exactly like
     * mixed-multinode (ARM firmware auto-detected via the
     * .zoul-firefly extension); kept as its own entry point so the
     * SPEC's Definition-of-Done commands match this binary verbatim
     * and CI can wire a Firefly-specific job.
     *
     * Convenience: if the caller passed exactly one firmware and no
     * -n flag, default to 2 nodes — Firefly broadcast/UDP tests are
     * always at least pairs, and the SPEC's example commands omit
     * the -n flag. The MSP430 `multinode` wrapper does the same. */
    if (strcmp(mode, "zoul-firefly-multinode") == 0) {
        int extra_argc = argc - 2;
        char **extra_argv = argv + 2;
        int has_n = 0;
        int firmware_count = 0;
        for (int i = 0; i < extra_argc; i++) {
            if ((strcmp(extra_argv[i], "-t") == 0 ||
                 strcmp(extra_argv[i], "-n") == 0 ||
                 strcmp(extra_argv[i], "--threads") == 0) &&
                i + 1 < extra_argc) {
                if (strcmp(extra_argv[i], "-n") == 0) has_n = 1;
                i++;  /* skip the value */
            } else if (extra_argv[i][0] != '-') {
                firmware_count++;
            }
        }
        if (!has_n && firmware_count == 1) {
            int new_argc = extra_argc + 2;
            char **new_argv = malloc((new_argc + 1) * sizeof(char *));
            for (int i = 0; i < extra_argc; i++) new_argv[i] = extra_argv[i];
            new_argv[extra_argc]     = (char *)"-n";
            new_argv[extra_argc + 1] = (char *)"2";
            new_argv[new_argc] = NULL;
            failures += run_sim(new_argc, new_argv);
            free(new_argv);
        } else {
            failures += run_sim(extra_argc, extra_argv);
        }
    }

    /* Nordic nRF52840 USB Dongle multinode wrapper. Same default-to-
     * 2-nodes convenience as the Firefly wrapper so the SPEC's example
     * commands match the binary verbatim. */
    if (strcmp(mode, "nrf52840-dongle-multinode") == 0) {
        int extra_argc = argc - 2;
        char **extra_argv = argv + 2;
        int has_n = 0;
        int firmware_count = 0;
        for (int i = 0; i < extra_argc; i++) {
            if ((strcmp(extra_argv[i], "-t") == 0 ||
                 strcmp(extra_argv[i], "-n") == 0 ||
                 strcmp(extra_argv[i], "--threads") == 0) &&
                i + 1 < extra_argc) {
                if (strcmp(extra_argv[i], "-n") == 0) has_n = 1;
                i++;
            } else if (extra_argv[i][0] != '-') {
                firmware_count++;
            }
        }
        if (!has_n && firmware_count == 1) {
            int new_argc = extra_argc + 2;
            char **new_argv = malloc((new_argc + 1) * sizeof(char *));
            for (int i = 0; i < extra_argc; i++) new_argv[i] = extra_argv[i];
            new_argv[extra_argc]     = (char *)"-n";
            new_argv[extra_argc + 1] = (char *)"2";
            new_argv[new_argc] = NULL;
            failures += run_sim(new_argc, new_argv);
            free(new_argv);
        } else {
            failures += run_sim(extra_argc, extra_argv);
        }
    }

    /* TrustZone-M split-image boot: load a secure + a normal-world ELF into
     * one nRF54L15 node and run, watching for the secure->non-secure handoff
     * and the SG-veneer round-trip.
     *   tz-boot <secure.nrf> <normal.nrf> [max_instrs] */
    if (strcmp(mode, "tz-boot") == 0) {
        if (argc < 4) {
            printf("Usage: test_runner tz-boot <secure.elf> <normal.elf> [max_instrs]\n");
            return 1;
        }
        long max_instrs = (argc >= 5) ? strtol(argv[4], NULL, 0) : 20000000;

        const arm_platform_config_t *pcfg = arm_platform_find("nrf54l15-dk");
        arm_platform_t plat;
        arm_platform_init(&plat, pcfg);

        if (arm_load_elf(&plat.cpu, argv[2]) != 0) {
            printf("  FAIL: cannot load secure image %s\n", argv[2]);
            return 1;
        }
        if (arm_load_elf(&plat.cpu, argv[3]) != 0) {
            printf("  FAIL: cannot load normal-world image %s\n", argv[3]);
            return 1;
        }
        printf("  Loaded secure=%s normal=%s; TZ=%d\n", argv[2], argv[3],
               arm_cpu_has_trustzone(&plat.cpu));

        arm_platform_set_console(&plat, tz_boot_tx, NULL);
        arm_cpu_reset(&plat.cpu);
        arm_step(&plat.cpu, (int)max_instrs);

        printf("\n  --- TrustZone transition counters ---\n");
        printf("  SG entries (NS->S):       %llu\n",
               (unsigned long long)plat.cpu.tz_sg_count);
        printf("  BXNS returns (S->NS):     %llu\n",
               (unsigned long long)plat.cpu.tz_bxns_count);
        printf("  secure exceptions:        %llu\n",
               (unsigned long long)plat.cpu.tz_secexc_count);
        printf("  final state: %s, PC=0x%08x\n",
               arm_cpu_is_secure(&plat.cpu) ? "Secure" : "Non-secure",
               plat.cpu.reg[15]);
        /* Success = the secure world (the SoC resets Secure) handed off to
         * Non-secure AND real world transitions were exercised. This is
         * app-independent; a matched banner ("Non-secure world" in the minimal
         * example) is reported as extra confirmation when present. */
        unsigned long long transitions =
            plat.cpu.tz_sg_count + plat.cpu.tz_bxns_count;
        int ok = !arm_cpu_is_secure(&plat.cpu) && transitions > 0;
        (void)tz_boot_saw_secret;
        printf("  %s: reached Non-secure=%d, transitions=%llu%s\n",
               ok ? "PASS" : "INCOMPLETE", !arm_cpu_is_secure(&plat.cpu),
               transitions, tz_boot_saw_ns ? " (banner seen)" : "");
        arm_platform_destroy(&plat);
        return ok ? 0 : 1;
    }

    /* Nordic nRF54L15 Development Kit (PCA10156) multinode wrapper. */
    if (strcmp(mode, "nrf54l15-dk-multinode") == 0) {
        int extra_argc = argc - 2;
        char **extra_argv = argv + 2;
        int has_n = 0;
        int firmware_count = 0;
        for (int i = 0; i < extra_argc; i++) {
            if ((strcmp(extra_argv[i], "-t") == 0 ||
                 strcmp(extra_argv[i], "-n") == 0 ||
                 strcmp(extra_argv[i], "--threads") == 0) &&
                i + 1 < extra_argc) {
                if (strcmp(extra_argv[i], "-n") == 0) has_n = 1;
                i++;
            } else if (extra_argv[i][0] != '-') {
                firmware_count++;
            }
        }
        if (!has_n && firmware_count == 1) {
            int new_argc = extra_argc + 2;
            char **new_argv = malloc((new_argc + 1) * sizeof(char *));
            for (int i = 0; i < extra_argc; i++) new_argv[i] = extra_argv[i];
            new_argv[extra_argc]     = (char *)"-n";
            new_argv[extra_argc + 1] = (char *)"2";
            new_argv[new_argc] = NULL;
            failures += run_sim(new_argc, new_argv);
            free(new_argv);
        } else {
            failures += run_sim(extra_argc, extra_argv);
        }
    }

    /* Nordic nRF52840 Development Kit (PCA10056) multinode wrapper. */
    if (strcmp(mode, "nrf52840-dk-multinode") == 0) {
        int extra_argc = argc - 2;
        char **extra_argv = argv + 2;
        int has_n = 0;
        int firmware_count = 0;
        for (int i = 0; i < extra_argc; i++) {
            if ((strcmp(extra_argv[i], "-t") == 0 ||
                 strcmp(extra_argv[i], "-n") == 0 ||
                 strcmp(extra_argv[i], "--threads") == 0) &&
                i + 1 < extra_argc) {
                if (strcmp(extra_argv[i], "-n") == 0) has_n = 1;
                i++;
            } else if (extra_argv[i][0] != '-') {
                firmware_count++;
            }
        }
        if (!has_n && firmware_count == 1) {
            int new_argc = extra_argc + 2;
            char **new_argv = malloc((new_argc + 1) * sizeof(char *));
            for (int i = 0; i < extra_argc; i++) new_argv[i] = extra_argv[i];
            new_argv[extra_argc]     = (char *)"-n";
            new_argv[extra_argc + 1] = (char *)"2";
            new_argv[new_argc] = NULL;
            failures += run_sim(new_argc, new_argv);
            free(new_argv);
        } else {
            failures += run_sim(extra_argc, extra_argv);
        }
    }

    /* Mixed-platform mode */
    if (strcmp(mode, "mixed-multinode") == 0) {
        failures += run_sim(argc - 2, argv + 2);
    }

    /* Test scripting mode (alias for mixed-multinode with test assertions) */
    if (strcmp(mode, "test") == 0) {
        failures += run_sim(argc - 2, argv + 2);
    }

    /* What this build can run, observe and check (docs/design/agent-plan.md).
     * JSON is the only format; --json is accepted for symmetry with tools
     * that have a human one. */
    if (strcmp(mode, "capabilities") == 0)
        return csim_print_capabilities(stdout);
    if (strcmp(mode, "config-convert") == 0)
        return run_config_convert(argc - 2, argv + 2);
    if (strcmp(mode, "config-roundtrip") == 0)
        return run_config_roundtrip(argc - 2, argv + 2) ? 1 : 0;
    if (strcmp(mode, "config-reject") == 0)
        return run_config_reject(argc - 2, argv + 2) ? 1 : 0;
    if (strcmp(mode, "config-depth") == 0)
        return run_config_depth(argc - 2, argv + 2) ? 1 : 0;
    if (strcmp(mode, "config-node-limit") == 0)
        return run_config_node_limit(argc - 2, argv + 2) ? 1 : 0;

    /* Timeline unit tests */
    if (strcmp(mode, "mock-host") == 0 || strcmp(mode, "all") == 0) {
        failures += run_mock_host_tests(verbose);
    }

    /* CC1200 chip-driver unit tests (L−1) */
    if (strcmp(mode, "cc1200-mock-host") == 0 || strcmp(mode, "all") == 0) {
        failures += run_cc1200_tests(verbose);
    }

    /* nRF54L15 SPIM register model (mock host, EasyDMA on a byte array) */
    if (strcmp(mode, "nrf54l15-spim") == 0 || strcmp(mode, "all") == 0) {
        failures += run_nrf54l15_spim_tests(verbose);
    }

    /* MX25R6435F flash (nRF54L15-DK on-board) chip tests */
    if (strcmp(mode, "mx25r6435f-mock-host") == 0 || strcmp(mode, "all") == 0) {
        failures += run_mx25r6435f_tests(verbose);
    }

    /* ENC28J60 Ethernet controller chip tests */
    if (strcmp(mode, "enc28j60-mock-host") == 0 || strcmp(mode, "all") == 0) {
        failures += run_enc28j60_tests(verbose);
    }

    /* radio_medium_t unit tests */
    if (strcmp(mode, "radio-medium") == 0 || strcmp(mode, "all") == 0) {
        failures += run_radio_medium_tests(verbose);
    }

    /* CC2538 RF core: auto-ACK timing/state and source matching */
    if (strcmp(mode, "cc2538-rfcore") == 0 || strcmp(mode, "all") == 0) {
        failures += run_cc2538_rfcore_tests(verbose);
    }

    /* nRF52840 RADIO clear channel assessment (real CPU clock, no firmware) */
    if (strcmp(mode, "nrf52840-radio") == 0 || strcmp(mode, "all") == 0) {
        failures += run_nrf52840_radio_tests(verbose);
    }

    /* sim_radio_bus unit tests (Phase 5 guardrail) */
    if (strcmp(mode, "radio-bus") == 0 || strcmp(mode, "all") == 0) {
        failures += run_radio_bus_tests(verbose);
    }

    /* sim_event_queue_t unit tests (kernel heap ordering + reschedule) */
    if (strcmp(mode, "event-queue") == 0 || strcmp(mode, "all") == 0) {
        failures += run_event_queue_tests(verbose);
    }

    /* Renode co-simulation (csim as clock slave) unit tests */
    if (strcmp(mode, "renode-cosim") == 0 || strcmp(mode, "all") == 0) {
        failures += run_renode_cosim_tests(verbose);
    }

    /* Shell tokenizer / time / selector / script-engine unit tests */
    if (strcmp(mode, "shell") == 0 || strcmp(mode, "all") == 0) {
        failures += run_shell_tests(verbose);
    }

    /* sim_fwvar, sim_layer, struct_layout, the rpl overlay from packets */
    if (strcmp(mode, "fwvar") == 0 || strcmp(mode, "all") == 0) {
        failures += run_fwvar_tests(verbose);
    }

    /* The energest engine on hand-made event streams */
    if (strcmp(mode, "energest") == 0 || strcmp(mode, "all") == 0) {
        failures += run_energest_tests(verbose);
    }

    if (strcmp(mode, "timeline") == 0 || strcmp(mode, "all") == 0) {
        failures += run_timeline_tests(verbose);
    }

    /* --ui-record's CBOR->JSON transcoder */
    if (strcmp(mode, "cbor-json") == 0 || strcmp(mode, "all") == 0) {
        failures += run_cbor_json_tests(verbose);
    }

    if (g_sim_exit_code != 0) return g_sim_exit_code;
    return failures > 0 ? 1 : 0;
}
