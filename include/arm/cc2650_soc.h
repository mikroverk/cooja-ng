/*
 * TI CC2650 (CC26x0 family) SoC memory model (SmartRF06EB).
 *
 * Cortex-M3 at 48 MHz, 128 KB flash at 0x0, 20 KB SRAM at 0x20000000,
 * GPRAM (flash cache / VIMS) 8 KB at 0x11000000, and RF core RAM 4 KB at
 * 0x21000000. csim does not carry TI's ROM: the stand-in mapped there is
 * driverlib built from the SimpleLink SDK sources behind the ROM API tables
 * (tools/ti-simplelink-rom/), plus the HAPI table.
 *
 * Plugs into `arm_platform_t` through `cc2650_soc_ops`.
 */
#ifndef CC2650_SOC_H
#define CC2650_SOC_H

#include "arm_platform.h"
#include "cc2650_rfc.h"

/* --- Memory map (TRM SWCU117I, "Memory Map"; driverlib inc/hw_memmap.h) --- */
#define CC2650_ROM_BASE         0x10000000u
#define CC2650_ROM_SIZE         0x1cc00u      /* real ROM; the stand-in image is smaller */
#define CC2650_HAPI_PORT        0x10040000u   /* csim-only, see tools/ti-simplelink-rom/hapi.c */
#define CC2650_GPRAM_BASE       0x11000000u
#define CC2650_GPRAM_SIZE       0x2000u
#define CC2650_RFC_RAM_BASE     0x21000000u
#define CC2650_RFC_RAM_SIZE     0x1000u
#define CC2650_FCFG1_BASE       0x50001000u
#define CC2650_FCFG1_SIZE       0x400u
#define CC2650_CCFG_BASE        0x50003000u
#define CC2650_CCFG_SIZE        0x1000u   /* mirrors the last flash sector */
#define CC2650_FLASH_SECTOR     0x1000u   /* 4 KB */

/* --- External interrupt numbers (vector - 16; inc/hw_ints.h) --- */
#define CC2650_IRQ_AON_RTC_COMB   4   /* INT_AON_RTC_COMB = 20 */
#define CC2650_IRQ_UART0          5   /* INT_UART0_COMB = 21 */
#define CC2650_IRQ_AON_GPIO_EDGE  0   /* INT_AON_GPIO_EDGE = 16 */
#define CC2650_IRQ_WDT            14  /* INT_WDT_IRQ = 30 */
#define CC2650_IRQ_RFC_CPE_1      2   /* INT_RFC_CPE_1 = 18 */
#define CC2650_IRQ_RFC_CPE_0      9   /* INT_RFC_CPE_0 = 25 */
#define CC2650_IRQ_RFC_HW_COMB   10   /* INT_RFC_HW_COMB = 26 */
#define CC2650_IRQ_RFC_CMD_ACK   11   /* INT_RFC_CMD_ACK = 27 */

/* Number of general-purpose DIOs (SoC has 32 DIOs but 31 GPIOs). */
#define CC2650_NUM_DIO          31

#define CC2650_UART_WIRE  1024           /* console input in flight, bytes */

struct cc2650_soc;

/* One peripheral window with a plain register store behind it; `kind` picks
 * the behaviour layered on top (CC2650_P_* in the .c). */
typedef struct cc2650_page {
    struct cc2650_soc *soc;
    uint32_t    base;          /* canonical 0x4xxx_xxxx / 0x5xxx_xxxx base */
    uint32_t    size;
    const char *name;
    int         kind;
    uint32_t   *regs;          /* size / 4 words */
} cc2650_page_t;

/* AON RTC.  The 64-bit counter SEC:SUBSEC advances 2^17 (1/32768 s) per
 * SCLK_LF edge; it is computed from the live clock, not stored.  On CC26x0
 * this is the system tick: TimerP/ClockP run on it, not GPT0. */
typedef struct cc2650_rtc {
    bool        enabled;
    int64_t     zero_ns;       /* live ns at which the counter read 0 */
    uint32_t    ctl;
    uint32_t    evflags;
    uint32_t    chctl;
    uint32_t    cmp[3];
    uint32_t    ch2cmpinc;
    uint32_t    ch1capt;
    uint32_t    subsec_latch;  /* SUBSEC as of the last SEC read */
    cpu_event_t ch_event[3];   /* per-channel compare crossing */
} cc2650_rtc_t;

/* Oscillator state behind DDI0 OSC: which source drives SCLK_HF / LF. */
typedef struct cc2650_osc {
    int         hf_src;        /* 0 = RCOSC_HF, 1 = XOSC_HF */
    int         lf_src;        /* 0 RCOSC_HF/1536, 1 XOSC_HF/1536, 2 RCOSC_LF, 3 XOSC_LF */
    bool        xosc_hf_ready;
    cpu_event_t xosc_hf_event;
    bool        xosc_hf_starting;
} cc2650_osc_t;

/* UART0: TI's PL011-derived UART with a 32-byte TX FIFO drained at the
 * programmed baud rate.  Unlike the CC13x2, the CC26x0 UART has no
 * end-of-transmission (EOT) interrupt. */
typedef struct cc2650_uart {
    uint32_t    ibrd, fbrd, lcrh, ctl, ifls, imsc, ris, dmactl;
    int         tx_count;                  /* bytes in the TX FIFO + shifter */
    uint8_t     tx_fifo[32];
    int         tx_head;
    bool        tx_busy;                   /* a byte is in the shifter */
    cpu_event_t tx_event;                  /* shifter done */
    uint8_t     rx_fifo[32];
    int         rx_head, rx_count;
    uint8_t     wire[CC2650_UART_WIRE];    /* console input not yet arrived */
    int         wire_head, wire_count;
    cpu_event_t rx_event;                  /* next character arrives */
    arm_uart_tx_callback tx_cb;
    void       *tx_user;
} cc2650_uart_t;

/* --- GPIO (DIO0..30) + IOC IOCFG mirror ---
 *
 * The CC2650 GPIO block (base 0x40022000) exposes per-DIO output/input
 * enable/event registers plus 32-bit word aliases (DOUT31_0, DIN31_0,
 * DOE31_0, EVFLAGS31_0, ...). The IOC block (base 0x40081000) holds one
 * 32-bit IOCFG word per DIO (offset 4*n) describing pull, edge detection
 * and interrupt enable. The model keeps the IOC words in a page and
 * mirrors the pull-up / input-enable bits into the GPIO state so that
 * gpio_levels() can compute the pin state the way the silicon does:
 *
 *   level = (dout & doe) | (pull_up & ~doe)          (output or pulled)
 *         = (level & ~din_forced) | (din_ext & din_forced)  (external)
 *
 * A rising/falling edge on a DIO whose IOCFG has the matching EDGE_DET bit
 * sets EVFLAGS31_0 and, if EDGE_IRQ_EN is set, raises INT_AON_GPIO_EDGE.
 *
 * Register layout per inc/hw_gpio.h (identical to the CC13x2 GPIO IP):
 *   0x00..0x1C  DOUTn_m / DINn_m / DOEn_m / EVFLAGSn_m  (byte per DIO)
 *   0x80 DOUT31_0, 0x90 DOUTSET31_0, 0xA0 DOUTCLR31_0, 0xB0 DOUTTGL31_0,
 *   0xC0 DIN31_0, 0xD0 DOE31_0, 0xE0 EVFLAGS31_0.
 */
typedef struct cc2650_gpio {
    uint32_t dout;        /* DOUT31_0: output data latch */
    uint32_t doe;         /* DOE31_0: output enable */
    uint32_t din_ext;     /* external pin level (set by the host) */
    uint32_t din_forced;  /* DIOs whose level comes from din_ext */
    uint32_t evflags;     /* EVFLAGS31_0: event flags (W1C) */
    uint32_t pull_up;     /* DIOs with IOCFG pull-up (mirror of IOC) */
    uint32_t input_en;    /* DIOs with IOCFG input enable (mirror of IOC) */
} cc2650_gpio_t;

/* Watchdog: a down-counter at 1.5 MHz (48 MHz / 32) computed from the
 * live clock.  Same IP as the CC13x2 WDT. */
typedef struct cc2650_wdt {
    uint32_t    load;
    uint32_t    ctl;
    bool        ris;
    bool        locked;
    int64_t     anchor_ns;     /* live ns at which VALUE read LOAD */
    bool        paused;        /* standby: the MCU clock the WDT counts is off */
    int64_t     paused_ns;     /* live ns the pause began */
    cpu_event_t event;         /* next expiry */
} cc2650_wdt_t;

typedef struct cc2650_soc {
    arm_platform_t *plat;

    /* Memories the CPU core does not map itself. */
    uint8_t         gpram[CC2650_GPRAM_SIZE];
    uint8_t         rfc_ram[CC2650_RFC_RAM_SIZE];
    uint32_t        fcfg1[CC2650_FCFG1_SIZE / 4];

    /* Register windows; see the page table in cc2650_soc.c. */
    cc2650_page_t  *pages;
    int             num_pages;

    /* Analog register file (DDI0 OSC: 32-bit registers). */
    uint32_t        ddi0[0x20];

    /* PRCM power-domain state (PDCTL0 / PDCTL1). */
    uint32_t        pd0, pd1;

    cc2650_rtc_t    rtc;
    cc2650_osc_t    osc;
    cc2650_uart_t   uart0;
    cc2650_wdt_t    wdt;
    cc2650_rfc_t    rfc;

    /* GPIO (DIO0..30) + IOC IOCFG mirror. */
    cc2650_gpio_t   gpio;
    cc2650_page_t  *pg_ioc;
    cc2650_page_t  *pg_aon_sysctl;

    /* Per-node identity the harness seeds before reset (FCFG1 MAC). */
    uint32_t        mac_15_4[2];
} cc2650_soc_t;

extern const arm_soc_ops_t cc2650_soc_ops;

static inline cc2650_soc_t *arm_platform_cc2650(arm_platform_t *plat) {
    return (plat && plat->config && plat->config->soc_ops == &cc2650_soc_ops)
           ? (cc2650_soc_t *)plat->soc : NULL;
}

/* Services the RF core model (cc2650_rfc.c) takes from the SoC. */
int64_t cc2650_live_ns(cc2650_soc_t *soc);
int64_t cc2650_rtc_ns_at(cc2650_soc_t *soc, int64_t live_ns);   /* ns on the AON RTC */
void    cc2650_schedule_at(cc2650_soc_t *soc, cpu_event_t *ev, int64_t fire_ns);
void    cc2650_cancel(cc2650_soc_t *soc, cpu_event_t *ev);
void    cc2650_irq(cc2650_soc_t *soc, int irq);
bool    cc2650_rfc_domain_on(cc2650_soc_t *soc);

/* A trace env variable's level, read once into *cache (start it at -1):
 * unset 0, set but empty 1, else its number. */
int     cc2650_env_level(int *cache, const char *name);

/* Seed the IEEE 802.15.4 address the factory config reports (FCFG1
 * MAC_15_4_0/1). Contiki builds its EUI-64 from it unless CCFG overrides. */
void cc2650_soc_set_ieee_addr(cc2650_soc_t *soc, const uint8_t addr[8]);

/* Drive an external DIO level (button, sensor, ...). level < 0 releases
 * the pin (it floats back to its pull state). Returns 1 if the pin level
 * changed (and an edge was detected), 0 otherwise. */
int cc2650_soc_set_input_pin(cc2650_soc_t *soc, int dio, int level);

/* Enqueue console input on UART0's receive wire (baud-paced delivery). */
int cc2650_uart_feed_rx(cc2650_soc_t *soc, const uint8_t *buf, int len);

#endif /* CC2650_SOC_H */
