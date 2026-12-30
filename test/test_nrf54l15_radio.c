/*
 * nRF54L15 RADIO: the signal strength that RSSISTART samples.
 *
 * An nrf54l15-dk platform with the CPU parked on a `b .` in RAM.  The test
 * programs the registers through the bus as a driver does, feeds a frame
 * byte by byte, and plays the channel with a fake energy source.
 */
#include "arm_platform.h"
#include "ieee_802154.h"
#include "nrf54l15_soc.h"
#include <stdio.h>
#include <string.h>

static int passed = 0;
static int failed = 0;

#define ASSERT(cond, msg) do {                                          \
    if (cond) { passed++; }                                             \
    else { failed++; printf("  FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
} while (0)

#define ASSERT_EQ(actual, expected, msg) do {                            \
    long long a_ = (long long)(actual), e_ = (long long)(expected);      \
    if (a_ == e_) { passed++; }                                          \
    else { failed++;                                                     \
        printf("  FAIL: %s: got %lld, want %lld (%s:%d)\n",              \
               msg, a_, e_, __FILE__, __LINE__); }                       \
} while (0)

/* RADIO registers (nRF54L15 datasheet). */
#define RADIO              0x5008A000u
#define TASKS_RXEN         (RADIO + 0x004)
#define TASKS_START        (RADIO + 0x008)
#define TASKS_DISABLE      (RADIO + 0x010)
#define TASKS_RSSISTART    (RADIO + 0x014)
#define TASKS_EDSTART      (RADIO + 0x020)
#define EVENTS_EDEND       (RADIO + 0x23C)
#define SHORTS             (RADIO + 0x400)
#define STATE              (RADIO + 0x520)
#define RSSISAMPLE         (RADIO + 0x718)
#define CRCSTATUS          (RADIO + 0xE0C)
#define PACKETPTR          (RADIO + 0xED0)
#define SHORT_ADDRESS_RSSISTART (1u << 4)

#define LOOP_ADDR 0x20001000u
#define BUFFER    0x20002000u
#define US        1000LL

static arm_platform_t plat;
static bool plat_live;
static arm_cpu_t *cpu;
static nrf54l15_soc_t *soc;

static int fake_dbm;
static int fake_energy(void *user, int radio_idx, int64_t at_ns, int64_t span_ns) {
    (void)user; (void)radio_idx; (void)at_ns; (void)span_ns;
    return fake_dbm;
}

static void run_for(int64_t ns) {
    arm_step_until(cpu, cpu->cycles + cpu_ns_to_cycles_ceil(ns, cpu->cpu_freq_hz));
}
static uint32_t rd(uint32_t a) { return arm_read32(cpu, a); }
static void wr(uint32_t a, uint32_t v) { arm_write32(cpu, a, v); }

static void setup(void) {
    if (plat_live) arm_platform_destroy(&plat);
    plat_live = true;
    arm_platform_init(&plat, arm_platform_find("nrf54l15-dk"));
    cpu = &plat.cpu;
    soc = arm_platform_nrf54l15(&plat);
    arm_write16(cpu, LOOP_ADDR, 0xE7FE);          /* b . */
    cpu->reg[ARM_PC] = LOOP_ADDR;
    cpu->xpsr = 1u << 24;
    soc->radio.energy_fn = fake_energy;
    soc->radio.energy_user = NULL;
    fake_dbm = -128;
    run_for(1000 * US);
    wr(PACKETPTR, BUFFER);
}

static void rx_on(void) {
    wr(TASKS_RXEN, 1);
    run_for(200 * US);
    wr(TASKS_START, 1);
    ASSERT_EQ(rd(STATE), NRF54L_RADIO_STATE_RX, "RXEN and START: receiving");
}

#define PSDU 12

/* A whole frame that arrives with the given level. */
static void receive_frame(int8_t dbm) {
    uint16_t crc = 0;
    soc->radio.rx_rssi = dbm;
    for (int i = 0; i < 4; i++) nrf54l_radio_receive_byte(soc, IEEE802154_PREAMBLE_BYTE);
    nrf54l_radio_receive_byte(soc, IEEE802154_SFD);
    nrf54l_radio_receive_byte(soc, PSDU);
    for (int i = 0; i < PSDU - 2; i++) {
        nrf54l_radio_receive_byte(soc, (uint8_t)i);
        crc = ieee802154_crc_add_bitrev(crc, (uint8_t)i);
    }
    nrf54l_radio_receive_byte(soc, ieee802154_bitrev((uint8_t)(crc >> 8)));
    nrf54l_radio_receive_byte(soc, ieee802154_bitrev((uint8_t)crc));
}

/* The drivers set ADDRESS_RSSISTART and read the frame's level after it.
 * RSSISAMPLE read 0. */
static void test_frame_rssi(void) {
    setup();
    wr(SHORTS, SHORT_ADDRESS_RSSISTART);
    rx_on();
    wr(EVENTS_EDEND, 0);
    receive_frame(-65);
    ASSERT_EQ(rd(CRCSTATUS), 1, "the frame is received");
    ASSERT_EQ(rd(RSSISAMPLE), 65, "RSSISAMPLE: the frame's -65 dBm");
    ASSERT_EQ(rd(EVENTS_EDEND), 0, "RSSISTART: no EDEND, which is energy detection's");

    /* The next frame's level, not the strongest or the first one. */
    wr(TASKS_START, 1);
    receive_frame(-88);
    ASSERT_EQ(rd(RSSISAMPLE), 88, "RSSISAMPLE: the next frame's -88 dBm");
}

/* The LQI replaces the first FCS byte in RAM.  The FCS byte stayed there, and
 * the driver took it for the LQI. */
static void test_frame_lqi(void) {
    static const struct { int8_t dbm; int lqi; } level[] = {
        { -65, 27 }, { -40, 52 }, { -92, 0 }, { -99, 0 },
    };
    for (int i = 0; i < 4; i++) {
        setup();
        rx_on();
        receive_frame(level[i].dbm);
        ASSERT_EQ(rd(CRCSTATUS), 1, "LQI: the frame is received");
        ASSERT_EQ(arm_read8(cpu, BUFFER + PSDU - 1), level[i].lqi, "LQI: dBm + 92, at least 0");
        ASSERT_EQ(arm_read8(cpu, BUFFER), PSDU, "LQI: the PHR is unchanged");
        ASSERT_EQ(arm_read8(cpu, BUFFER + PSDU - 2), PSDU - 3, "LQI: the payload is unchanged");
    }
}

/* Without the short nothing samples: the register keeps its value. */
static void test_sample_only_on_request(void) {
    setup();
    rx_on();
    fake_dbm = -60;
    wr(TASKS_RSSISTART, 1);
    ASSERT_EQ(rd(RSSISAMPLE), 60, "RSSISAMPLE: a signal on the channel, -60 dBm");
    receive_frame(-75);
    ASSERT_EQ(rd(RSSISAMPLE), 60, "no short: the frame does not change RSSISAMPLE");
}

static void test_channel_rssi(void) {
    setup();
    rx_on();
    wr(TASKS_RSSISTART, 1);
    ASSERT_EQ(rd(RSSISAMPLE), 100, "RSSISAMPLE: the noise floor on a quiet channel");
    wr(TASKS_DISABLE, 1);
    run_for(200 * US);
    fake_dbm = -60;
    wr(TASKS_RSSISTART, 1);
    ASSERT_EQ(rd(RSSISAMPLE), 100, "RSSISAMPLE: the receiver off measures nothing");
    wr(EVENTS_EDEND, 0);
    wr(TASKS_EDSTART, 1);
    ASSERT_EQ(rd(EVENTS_EDEND), 1, "EDSTART: still ends with EDEND");
}

/* A reset clears the sample, but the radio still hears the channel. */
static void test_reset(void) {
    setup();
    rx_on();
    fake_dbm = -60;
    wr(TASKS_RSSISTART, 1);
    ASSERT_EQ(rd(RSSISAMPLE), 60, "before the reset: -60 dBm");
    arm_platform_reset_peripherals(&plat);
    ASSERT_EQ(rd(RSSISAMPLE), 0, "reset: RSSISAMPLE cleared");
    run_for(1000 * US);
    rx_on();
    wr(TASKS_RSSISTART, 1);
    ASSERT_EQ(rd(RSSISAMPLE), 60, "after the reset: the channel is still heard");
}

int run_nrf54l15_radio_tests(int verbose) {
    (void)verbose;
    printf("=== nRF54L15 RADIO: signal strength ===\n");
    passed = failed = 0;
    test_frame_rssi();
    test_frame_lqi();
    test_sample_only_on_request();
    test_channel_rssi();
    test_reset();
    if (plat_live) arm_platform_destroy(&plat);
    plat_live = false;
    printf("  %d passed, %d failed\n", passed, failed);
    return failed;
}
