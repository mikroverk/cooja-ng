/*
 * CC2650 RF core — see include/arm/cc2650_rfc.h.
 *
 * Field offsets are those of the driverlib command structures on the
 * 32-bit target (rf_common_cmd.h, rf_ieee_cmd.h, rf_data_entry.h); flag
 * bits are RFC_DBELL's (inc/hw_rfc_dbell.h). Where the model chooses a
 * latency or an order the documentation does not give, the comment says so.
 *
 * IEEE 802.15.4 only (2.4 GHz): the CC2650 has no sub-GHz proprietary
 * mode, so this is the IEEE-only subset of the CC13x2 model.
 */
#include "cc2650_rfc.h"
#include "cc2650_soc.h"
#include "arm_cpu.h"
#include "ieee_802154.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- Doorbell register offsets (inc/hw_rfc_dbell.h) --- */
#define DB_CMDR       0x00
#define DB_CMDSTA     0x04
#define DB_RFHWIFG    0x08
#define DB_RFHWIEN    0x0C
#define DB_RFCPEIFG   0x10
#define DB_RFCPEIEN   0x14
#define DB_RFCPEISL   0x18
#define DB_RFACKIFG   0x1C
#define DB_SYSGPOCTL  0x20

/* RFCPEIFG bits (rf_mailbox.h IRQ_*) */
#define IRQ_COMMAND_DONE        (1u << 0)
#define IRQ_LAST_COMMAND_DONE   (1u << 1)
#define IRQ_FG_COMMAND_DONE     (1u << 2)
#define IRQ_LAST_FG_COMMAND_DONE (1u << 3)
#define IRQ_TX_DONE             (1u << 4)
#define IRQ_TX_ACK              (1u << 5)
#define IRQ_RX_IGNORED          (1u << 18)
#define IRQ_RX_OK               (1u << 16)
#define IRQ_RX_NOK              (1u << 17)
#define IRQ_RX_BUF_FULL         (1u << 22)
#define IRQ_RX_ENTRY_DONE       (1u << 23)
#define IRQ_MODULES_UNLOCKED    (1u << 29)
#define IRQ_BOOT_DONE           (1u << 30)
/* RFHWIFG */
#define HWIRQ_MDMSOFT           (1u << 5)

/* PWMCLKEN (inc/hw_rfc_pwr.h) */
#define PWM_CPE                 (1u << 1)
#define PWM_RAT                 (1u << 7)

/* CMDSTA results (rf_mailbox.h CMDSTA_*) */
#define CMDSTA_DONE             0x01u
#define CMDSTA_ILLEGAL_POINTER  0x81u
#define CMDSTA_UNKNOWN_CMD      0x82u
#define CMDSTA_UNKNOWN_DIR_CMD  0x83u
#define CMDSTA_CONTEXT_ERROR    0x85u
#define CMDSTA_SCHEDULING_ERROR 0x86u

/* Command numbers (IEEE 802.15.4 only; the CC2650 has no CMD_PROP_*). */
#define CMD_NOP                 0x0801
#define CMD_RADIO_SETUP         0x0802
#define CMD_FS                  0x0803
#define CMD_FS_OFF              0x0804
#define CMD_SYNC_STOP_RAT       0x0809
#define CMD_SYNC_START_RAT      0x080A
#define CMD_FS_POWERUP          0x080C
#define CMD_FS_POWERDOWN        0x080D
#define CMD_ABORT               0x0401
#define CMD_STOP                0x0402
#define CMD_GET_RSSI            0x0403
#define CMD_START_RAT           0x0405
#define CMD_PING                0x0406
#define CMD_BUS_REQUEST         0x040E
#define CMD_RF_CLK_CTL          0x0607  /* the RF driver's RF_CMD0: clock control */
#define CMD_SET_RAT_CMP         0x000A
#define CMD_SET_TX_POWER        0x0010
#define CMD_UPDATE_FS           0x0011
#define CMD_IEEE_RX             0x2801
#define CMD_IEEE_TX             0x2C01
#define CMD_IEEE_CSMA           0x2C02
#define CMD_IEEE_RX_ACK         0x2C03
#define CMD_IEEE_MOD_CCA        0x2001
#define CMD_IEEE_MOD_FILT       0x2002
#define CMD_IEEE_ABORT_FG       0x2401
#define CMD_IEEE_STOP_FG        0x2402
#define CMD_IEEE_CCA_REQ        0x2403

/* Status words */
#define ST_IDLE                 0x0000
#define ST_PENDING              0x0001
#define ST_ACTIVE               0x0002
#define ST_DONE_OK              0x0400
#define ST_DONE_STOPPED         0x0404
#define ST_DONE_ABORT           0x0405
#define ST_ERROR_PAST_START     0x0800
#define ST_ERROR_PAR            0x0803
#define ST_ERROR_CMDID          0x0805
#define ST_ERROR_NO_SETUP       0x0807
#define ST_ERROR_SYNTH_PROG     0x0809
#define IEEE_DONE_OK            0x2400
#define IEEE_DONE_BUSY          0x2401
#define IEEE_DONE_STOPPED       0x2402
#define IEEE_DONE_ACK           0x2403
#define IEEE_DONE_ACKPEND       0x2404
#define IEEE_DONE_TIMEOUT       0x2405
#define IEEE_DONE_ABORT         0x2407
#define IEEE_ERROR_PAR          0x2800
#define IEEE_ERROR_NO_SETUP     0x2801
#define IEEE_ERROR_NO_FS        0x2802

/* Radio-operation header: commandNo @0, status @2, pNextOp @4,
 * startTime @8, startTrigger @12, condition @13. */
#define OP_STATUS    2
#define OP_NEXT      4
#define OP_STARTTIME 8
#define OP_TRIGGER   12
#define OP_CONDITION 13

#define TRIG_NOW      0
#define TRIG_NEVER    1
#define TRIG_ABSTIME  2
#define TRIG_REL_START 4
#define TRIG_PAST_BM  0x80

#define COND_ALWAYS        0
#define COND_NEVER         1
#define COND_STOP_ON_FALSE 2
#define COND_STOP_ON_TRUE  3
#define COND_SKIP_ON_FALSE 4
#define COND_SKIP_ON_TRUE  5

/* Data entries (rf_data_entry.h): pNextEntry @0, status @4, config @5
 * (type [1:0], lenSz [3:2]), length @6, data @8. */
#define DE_PENDING   0
#define DE_ACTIVE    1
#define DE_BUSY      2
#define DE_FINISHED  3
#define DE_TYPE_PTR  2             /* rfc_dataEntryPointer_t: pData @8 */

/* Latencies.  The TRM gives no per-command execution times; these are of
 * the order the RF driver itself budgets (it clamps the measured power-up
 * time to 300..2500 us, RFCC26X2_multiMode.c) and keep power-up through an
 * active RX well inside the ~1 ms Contiki's get_rssi() waits.  The 2.4 GHz
 * IEEE PHY is identical on the CC2650 and CC13x2, so the IEEE constants
 * carry over. */
/* TODO: estimated timing copied from CC1352. */
#define SETUP_NS        150000    /* CMD_RADIO_SETUP */
/* TODO: estimated timing copied from CC1352. */
#define FS_NS           140000    /* CMD_FS: synthesizer calibrate + lock */
/* TODO: estimated timing copied from CC1352. */
#define RAT_SYNC_NS      31000    /* CMD_SYNC_START/STOP_RAT: one RTC edge */
/* TODO: estimated timing copied from CC1352. */
#define IEEE_BYTE_NS     32000    /* 2 O-QPSK symbols at 62.5 ksym/s */
/* TODO: estimated timing copied from CC1352. */
#define IEEE_TURNAROUND_NS 192000 /* aTurnaroundTime: 12 symbols (802.15.4 PHY) */
#define IEEE_MAX_PSDU      127    /* aMaxPHYPacketSize */

/* RSSI the receiver reports without a frame: an idle channel at the
 * sensitivity floor, and a carrier it can sense but has not synced to. */
#define RSSI_IDLE_DBM   (-110)

enum { RX_HUNT = 0, RX_LEN, RX_PAYLOAD };

/* ============================================================
 * Helpers
 * ============================================================ */

static arm_cpu_t *cpu_of(cc2650_rfc_t *rfc) { return &rfc->soc->plat->cpu; }
static int64_t now_ns(cc2650_rfc_t *rfc) { return cc2650_live_ns(rfc->soc); }

static uint8_t  rd8(cc2650_rfc_t *r, uint32_t a)  { return arm_read8(cpu_of(r), a); }
static uint16_t rd16(cc2650_rfc_t *r, uint32_t a) {
    return (uint16_t)(rd8(r, a) | (rd8(r, a + 1) << 8));
}
static uint32_t rd32(cc2650_rfc_t *r, uint32_t a) {
    return (uint32_t)rd16(r, a) | ((uint32_t)rd16(r, a + 2) << 16);
}
static void wr8(cc2650_rfc_t *r, uint32_t a, uint8_t v) { arm_write8(cpu_of(r), a, v); }
static void wr16(cc2650_rfc_t *r, uint32_t a, uint16_t v) {
    wr8(r, a, (uint8_t)v); wr8(r, a + 1, (uint8_t)(v >> 8));
}
static void wr32(cc2650_rfc_t *r, uint32_t a, uint32_t v) {
    wr16(r, a, (uint16_t)v); wr16(r, a + 2, (uint16_t)(v >> 16));
}

/* CC2650_RFC_TRACE=1: commands, status, frames; =2 adds every RX byte. */
static int trace_level(void) {
    static int t = -1;
    return cc2650_env_level(&t, "CC2650_RFC_TRACE");
}
static int trace_on(void) { return trace_level() > 0; }
#define RTRC(rfc, ...) do { if (trace_on()) { \
    fprintf(stderr, "[rfc %d %10.6f] ", (rfc)->node_id, (double)now_ns(rfc) / 1e9); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void update_irqs(cc2650_rfc_t *rfc) {
    uint32_t m = rfc->cpeifg & rfc->cpeien;
    if (m & ~rfc->cpeisl) cc2650_irq(rfc->soc, CC2650_IRQ_RFC_CPE_0);
    if (m & rfc->cpeisl)  cc2650_irq(rfc->soc, CC2650_IRQ_RFC_CPE_1);
    if (rfc->hwifg & rfc->hwien) cc2650_irq(rfc->soc, CC2650_IRQ_RFC_HW_COMB);
}

static void raise_cpe(cc2650_rfc_t *rfc, uint32_t bits) {
    rfc->cpeifg |= bits;
    update_irqs(rfc);
}

/* RAT ticks (4 MHz) at a time on the live clock: locked to the AON RTC,
 * rat0 being the RAT value when the RTC read 0 (CMD_SYNC_START_RAT). */
static uint32_t rat_at(cc2650_rfc_t *rfc, int64_t ns) {
    int64_t rtc = cc2650_rtc_ns_at(rfc->soc, ns);
    return rfc->rat0 + (uint32_t)(((uint64_t)rtc * 4u) / 1000u);
}
static uint32_t rat_now(cc2650_rfc_t *rfc) { return rat_at(rfc, now_ns(rfc)); }

/* The CC2650 is 2.4 GHz only: one medium slot (slot 0). */
static void push_channel(cc2650_rfc_t *rfc) {
    sim_host_t *h = &rfc->soc->plat->host;
    int ch = -1;
    if (rfc->freq_khz >= 2400000u) {
        ch = 11 + (int)(((int64_t)rfc->freq_khz - 2405000 + 2500) / 5000);
    }
    if (ch == rfc->channel) return;
    if (h->radio_set_channel) {
        if (rfc->channel >= 0)
            h->radio_set_channel(h->radio_user_data, 0, -1);
        h->radio_set_channel(h->radio_user_data, 0, ch);
    }
    RTRC(rfc, "channel %d on slot 0 (%u kHz)", ch, rfc->freq_khz);
    rfc->channel = ch;
}

/* ============================================================
 * Radio-operation engine
 * ============================================================ */

static bool is_fg(uint16_t cmd) { return (cmd & 0xFC00) == 0x2C00; }
static cc2650_rfc_op_t *slot_for(cc2650_rfc_t *rfc, uint16_t cmd) {
    return is_fg(cmd) ? &rfc->fg : &rfc->bg;
}

static void op_start(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s, uint32_t addr);
static void op_run(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s);
static void chain_ev_cb(void *user, cpu_event_t *ev);

/* Synchronous pNextOp chaining nests this deep before the next operation
 * is deferred (op_finish). Contiki and Zephyr chains are 2-3 long. */
#define CHAIN_SYNC_MAX  16
#define CHAIN_DEFER_NS  1000

static void set_status(cc2650_rfc_t *rfc, uint32_t op, uint16_t st) {
    wr16(rfc, op + OP_STATUS, st);
}

/* Where an RX entry's data goes: inline at @8 for a general entry
 * (Contiki), at the buffer pData @8 points to for a pointer entry
 * (Zephyr's CC13xx drivers); `length` is the room either way. */
static uint32_t entry_data(cc2650_rfc_t *rfc, uint32_t e) {
    return ((rd8(rfc, e + 5) & 3u) == DE_TYPE_PTR) ? rd32(rfc, e + 8) : e + 8;
}

/* An operation finished with `status`; `result` is the TRUE/FALSE its
 * definition gives (DONE_OK-class = TRUE). Raise the done flags and follow
 * pNextOp per the condition rule (rf_common_cmd.h condition). */
static void op_finish(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s, uint16_t status,
                      bool result, bool chain) {
    uint32_t op = s->addr;
    bool fg = (s == &rfc->fg);
    cc2650_cancel(rfc->soc, &s->ev);
    set_status(rfc, op, status);
    RTRC(rfc, "op 0x%08x cmd 0x%04x done status 0x%04x", op, s->cmd, status);
    s->addr = 0;
    s->stop_req = false;
    if (rfc->rx.active && rfc->rx.op == op) rfc->rx.active = false;

    uint32_t next = 0;
    if (chain) {
        uint8_t cond = rd8(rfc, op + OP_CONDITION);
        int rule = cond & 0x0F, nskip = (cond >> 4) & 0x0F;
        uint32_t p = rd32(rfc, op + OP_NEXT);
        switch (rule) {
        case COND_ALWAYS:        next = p; break;
        case COND_NEVER:         next = 0; break;
        case COND_STOP_ON_FALSE: next = result ? p : 0; break;
        case COND_STOP_ON_TRUE:  next = result ? 0 : p; break;
        case COND_SKIP_ON_FALSE:
        case COND_SKIP_ON_TRUE: {
            bool skip = (rule == COND_SKIP_ON_FALSE) ? !result : result;
            next = p;
            if (skip) {
                for (int i = 0; i < nskip + 1 && next; i++)
                    next = rd32(rfc, next + OP_NEXT);
            }
            break;
        }
        default: next = 0; break;
        }
    }
    uint32_t done = fg ? IRQ_FG_COMMAND_DONE : IRQ_COMMAND_DONE;
    if (!next) done |= fg ? IRQ_LAST_FG_COMMAND_DONE : IRQ_LAST_COMMAND_DONE;
    if (fg) rfc->ieee.ack_listen = false;
    if (fg && !next && rfc->ieee.bg_suspended) {
        /* A transmit chain is over: the background RX resumes, hunting.
         * (A chain that never took the radio, e.g. RX_ACK, leaves a frame
         * the background RX is receiving alone.) */
        rfc->ieee.bg_suspended = false;
        rfc->rx.state = RX_HUNT;
        rfc->rx.shift = 0;
    }
    raise_cpe(rfc, done);
    if (!next) return;
    if (rfc->chain_depth >= CHAIN_SYNC_MAX) {
        /* Operations that finish at once (NOP, FS_OFF ...) chain by
         * recursion here; a chain that loops back on itself would never
         * unwind. The radio CPU takes time per command, so the next one
         * starts a microsecond later and the recursion starts over. */
        rfc->chain_next = next;
        rfc->chain_ev.callback = chain_ev_cb;
        rfc->chain_ev.user_data = rfc;
        cc2650_schedule_at(rfc->soc, &rfc->chain_ev, now_ns(rfc) + CHAIN_DEFER_NS);
        return;
    }
    rfc->chain_depth++;
    op_start(rfc, slot_for(rfc, rd16(rfc, next)), next);
    rfc->chain_depth--;
}

static void chain_ev_cb(void *user, cpu_event_t *ev) {
    (void)ev;
    cc2650_rfc_t *rfc = user;
    uint32_t next = rfc->chain_next;
    rfc->chain_next = 0;
    if (next) op_start(rfc, slot_for(rfc, rd16(rfc, next)), next);
}

static void op_ev_cb(void *user, cpu_event_t *ev) {
    cc2650_rfc_t *rfc = user;
    cc2650_rfc_op_t *s = (ev == &rfc->fg.ev) ? &rfc->fg : &rfc->bg;
    if (s->addr) op_run(rfc, s);
}

static void op_after(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s, int64_t delay_ns) {
    s->ev.callback = op_ev_cb;
    s->ev.user_data = rfc;
    cc2650_schedule_at(rfc->soc, &s->ev, now_ns(rfc) + delay_ns);
}

/* Start an operation in its slot: honour the start trigger, then mark it
 * ACTIVE (synchronously — TI's driver busy-waits on that) and run it. */
static void op_start(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s, uint32_t addr) {
    if (s->addr) {
        /* A second operation for a busy slot: the chain ends here. */
        RTRC(rfc, "op 0x%08x refused: slot busy with 0x%08x", addr, s->addr);
        set_status(rfc, addr, ST_ERROR_PAR);
        return;
    }
    s->addr = addr;
    s->cmd = rd16(rfc, addr);
    s->phase = 0;
    s->stop_req = false;
    rfc->stat_cmds++;
    uint8_t trig = rd8(rfc, addr + OP_TRIGGER);
    int ttype = trig & 0x0F;
    RTRC(rfc, "op 0x%08x cmd 0x%04x start trig %d", addr, s->cmd, ttype);
    if (ttype == TRIG_ABSTIME) {
        uint32_t when = rd32(rfc, addr + OP_STARTTIME);
        int32_t d = (int32_t)(when - rat_now(rfc));
        if (d > 0) {
            set_status(rfc, addr, ST_PENDING);
            s->phase = -1;                              /* waiting to start */
            op_after(rfc, s, (int64_t)d * 250);         /* 4 MHz RAT ticks */
            return;
        }
        if (!(trig & TRIG_PAST_BM)) {
            op_finish(rfc, s, ST_ERROR_PAST_START, false, false);
            return;
        }
    } else if (ttype == TRIG_NEVER) {
        set_status(rfc, addr, ST_PENDING);
        s->phase = -2;                                  /* never starts by itself */
        return;
    } else if (ttype != TRIG_NOW) {
        /* Relative triggers: Contiki uses TRIG_NOW/ABSTIME only for start. */
        RTRC(rfc, "op 0x%08x: start trigger %d taken as NOW", addr, ttype);
    }
    set_status(rfc, addr, ST_ACTIVE);
    op_run(rfc, s);
}

/* --- Individual operations --- */

static void ieee_rx_byte(cc2650_rfc_t *rfc, uint8_t byte, int8_t rssi);
static int8_t current_rssi(cc2650_rfc_t *rfc);
static int8_t current_rssi_over(cc2650_rfc_t *rfc, int64_t span_ns);
static int ieee_cca_state(cc2650_rfc_t *rfc, int64_t span_ns, int8_t *rssi, uint8_t *info);
static void ieee_rx_begin(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s);
static void ieee_tx_emit(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s, int64_t *air_ns);
static void rx_stop(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s, bool abort);

static void op_run(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s) {
    uint32_t op = s->addr;
    if (s->phase == -1) {                           /* ABSTIME start reached */
        s->phase = 0;
        set_status(rfc, op, ST_ACTIVE);
    }
    switch (s->cmd) {
    case CMD_NOP:
        op_finish(rfc, s, ST_DONE_OK, true, true);
        return;

    case CMD_RADIO_SETUP:
        if (s->phase == 0) {
            s->phase = 1;
            op_after(rfc, s, SETUP_NS);
            return;
        }
        rfc->setup_done = true;
        op_finish(rfc, s, ST_DONE_OK, true, true);
        return;

    case CMD_FS:
        if (s->phase == 0) {
            s->phase = 1;
            op_after(rfc, s, FS_NS);
            return;
        }
        {
            uint16_t f = rd16(rfc, op + 14), frac = rd16(rfc, op + 16);
            uint32_t khz = (uint32_t)f * 1000u + (uint32_t)(((uint32_t)frac * 1000u) >> 16);
            /* The synthesizer locks only in the band the last setup command
             * configured.  In IEEE mode a sub-GHz frequency ends
             * ERROR_SYNTH_PROG; CMD_IEEE_RX's channel field is what tunes
             * the radio. */
            if (rfc->setup_done && khz < 2000000u) {
                rfc->synth_ok = false;
                op_finish(rfc, s, ST_ERROR_SYNTH_PROG, false, true);
                return;
            }
            rfc->freq_khz = khz;
        }
        rfc->synth_ok = true;
        push_channel(rfc);
        op_finish(rfc, s, ST_DONE_OK, true, true);
        return;

    case CMD_FS_OFF:
    case CMD_FS_POWERDOWN:
        rfc->synth_ok = false;
        op_finish(rfc, s, ST_DONE_OK, true, true);
        return;

    case CMD_FS_POWERUP:
        op_finish(rfc, s, ST_DONE_OK, true, true);
        return;

    case CMD_SYNC_START_RAT:
    case CMD_SYNC_STOP_RAT:
        if (s->phase == 0) {
            s->phase = 1;
            op_after(rfc, s, RAT_SYNC_NS);
            return;
        }
        if (s->cmd == CMD_SYNC_START_RAT) {
            /* Start (or re-sync, when already running) with the given rat0. */
            rfc->rat0 = rd32(rfc, op + 16);
            rfc->rat_running = true;
        } else {
            wr32(rfc, op + 16, rfc->rat0);
            rfc->rat_running = false;
        }
        op_finish(rfc, s, ST_DONE_OK, true, true);
        return;

    case CMD_IEEE_RX:
        if (!rfc->setup_done) {
            op_finish(rfc, s, IEEE_ERROR_NO_SETUP, false, false);
            return;
        }
        if (s->phase == 0) {
            /* channel @14: 11..26 tunes the synthesizer, 0 uses the one
             * CMD_FS programmed.  Anything else ends IEEE_ERROR_PAR and
             * leaves the synthesizer unprogrammed (measured: the next
             * CMD_IEEE_TX ends IEEE_ERROR_NO_FS). */
            uint8_t ch = rd8(rfc, op + 14);
            if (ch != 0 && (ch < 11 || ch > 26)) {
                rfc->synth_ok = false;
                op_finish(rfc, s, IEEE_ERROR_PAR, false, false);
                return;
            }
            if (ch == 0 && !rfc->synth_ok) {
                op_finish(rfc, s, IEEE_ERROR_NO_FS, false, false);
                return;
            }
            ieee_rx_begin(rfc, s);
            return;
        }
        op_finish(rfc, s, IEEE_DONE_OK, true, true);   /* endTrigger */
        return;

    case CMD_IEEE_TX:
        if (!rfc->setup_done) {
            op_finish(rfc, s, IEEE_ERROR_NO_SETUP, false, false);
            return;
        }
        if (s->phase == 0) {
            if (!rfc->synth_ok) {
                /* Measured: ends at once, before any turnaround. */
                op_finish(rfc, s, IEEE_ERROR_NO_FS, false, false);
                return;
            }
            /* Transmitting takes the radio from a background RX from the
             * moment the operation is ACTIVE until the frame is out.
             * CMD_IEEE_RX_ACK does not: it watches the background RX's
             * frames for its ACK (which that RX also stores — Contiki's
             * CSMA, without CSMA_USE_RADIO_ACK, reads the ACK from the
             * RX queue). */
            rfc->ieee.bg_suspended = true;
            /* RX -> TX turnaround before the first preamble symbol. */
            s->phase = 1;
            op_after(rfc, s, IEEE_TURNAROUND_NS);
            return;
        }
        if (s->phase == 1) {
            int64_t air = 0;
            ieee_tx_emit(rfc, s, &air);
            s->phase = 2;
            op_after(rfc, s, air);
            return;
        }
        raise_cpe(rfc, IRQ_TX_DONE);
        rfc->stat_tx++;
        rfc->ieee.bg_suspended = false;         /* the receiver is back */
        rfc->rx.state = RX_HUNT;
        rfc->rx.shift = 0;
        op_finish(rfc, s, IEEE_DONE_OK, true, true);
        return;

    case CMD_IEEE_CSMA:
        /* Unslotted CSMA-CA (rf_ieee_cmd.h rfc_CMD_IEEE_CSMA_t):
         * randomState @14, macMaxBE @16, macMaxCSMABackoffs @17,
         * csmaConfig @18, NB @19, BE @20, lastRssi @22, lastTimeStamp @24.
         * Back off random(2^BE) unit periods of 20 symbols, then assess the
         * channel for 8 symbols with the background RX's CCA settings.
         * Idle ends IEEE_DONE_OK (TRUE: the chained CMD_IEEE_TX runs);
         * busy raises NB and BE and backs off again, until NB exceeds
         * macMaxCSMABackoffs: IEEE_DONE_BUSY (FALSE). Zephyr's CC13xx
         * driver sends every frame this way. Slotted mode is not modelled. */
        if (!rfc->setup_done) {
            op_finish(rfc, s, IEEE_ERROR_NO_SETUP, false, false);
            return;
        }
        if (s->phase == 0 || s->phase == 3) {
            uint8_t be = rd8(rfc, op + 20);
            uint16_t lfsr = rd16(rfc, op + 14);
            if (lfsr == 0) {
                if (!rfc->ieee.csma_lfsr)
                    rfc->ieee.csma_lfsr = (uint16_t)(0xACE1u ^ (uint16_t)(rfc->node_id * 0x9E37u));
                lfsr = rfc->ieee.csma_lfsr;
            }
            uint32_t backoffs = 0, range = (be >= 16) ? 0xFFFFu : ((1u << be) - 1u);
            for (int i = 0; i < 16; i++)           /* x^16+x^14+x^13+x^11+1 */
                lfsr = (uint16_t)((lfsr >> 1) ^ ((lfsr & 1u) ? 0xB400u : 0u));
            if (!lfsr) lfsr = 0xACE1u;
            backoffs = range ? (uint32_t)lfsr % (range + 1u) : 0;
            if (rd16(rfc, op + 14)) wr16(rfc, op + 14, lfsr);
            else rfc->ieee.csma_lfsr = lfsr;
            s->phase = 1;
            op_after(rfc, s, (int64_t)backoffs * 20 * 16000);
            return;
        }
        if (s->phase == 1) {                      /* backoff over: CCA window */
            s->phase = 2;
            op_after(rfc, s, 8 * 16000);
            return;
        }
        {
            int8_t r;
            uint8_t info;
            int st = ieee_cca_state(rfc, 8 * 16000, &r, &info);  /* the 8-symbol window */
            wr8(rfc, op + 22, (uint8_t)r);
            wr32(rfc, op + 24, rat_now(rfc));
            if (st == 0) {
                op_finish(rfc, s, IEEE_DONE_OK, true, true);
                return;
            }
            uint8_t nb = (uint8_t)(rd8(rfc, op + 19) + 1);
            uint8_t be = rd8(rfc, op + 20), max_be = rd8(rfc, op + 16);
            if (be < max_be) be++;
            wr8(rfc, op + 19, nb);
            wr8(rfc, op + 20, be);
            if (nb > rd8(rfc, op + 17)) {
                op_finish(rfc, s, IEEE_DONE_BUSY, false, true);
                return;
            }
            s->phase = 3;
            op_run(rfc, s);
            return;
        }

    case CMD_IEEE_RX_ACK:
        if (s->phase == 0) {
            /* Listen for the ACK of the frame just sent; endTrigger
             * (TRIG_REL_START, endTime in RAT ticks) bounds the wait. */
            rfc->ieee.ack_listen = true;
            rfc->ieee.ack_seq = rd8(rfc, op + 14);
            rfc->rx.state = RX_HUNT;
            rfc->rx.shift = 0;
            uint8_t et = rd8(rfc, op + 15) & 0x0F;
            uint32_t t = rd32(rfc, op + 16);
            int64_t d = (et == TRIG_ABSTIME) ? (int64_t)(int32_t)(t - rat_now(rfc)) * 250
                                             : (int64_t)t * 250;
            s->phase = 1;
            if (et != TRIG_NEVER) op_after(rfc, s, d > 0 ? d : 0);
            return;
        }
        rfc->ieee.ack_listen = false;
        op_finish(rfc, s, IEEE_DONE_TIMEOUT, false, true);
        return;

    default:
        RTRC(rfc, "op 0x%08x: unsupported command 0x%04x", op, s->cmd);
        fprintf(stderr, "[cc2650 rfc] unsupported radio operation 0x%04x\n", s->cmd);
        op_finish(rfc, s, ST_ERROR_CMDID, false, false);
        return;
    }
}

/* Stop the open RX gracefully: a frame in reception completes first. */
static void rx_stop(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s, bool abort) {
    if (!abort && rfc->rx.state != RX_HUNT) {
        s->stop_req = true;
        return;
    }
    cc2650_cancel(rfc->soc, &s->ev);
    rfc->rx.active = false;
    uint16_t st = abort ? IEEE_DONE_ABORT : IEEE_DONE_STOPPED;
    op_finish(rfc, s, st, false, false);
}

/* ============================================================
 * IEEE 802.15.4 mode (CMD_IEEE_RX / TX / RX_ACK, rf_ieee_cmd.h)
 * ============================================================ */

/* On air at 2.4 GHz a frame is what every csim 2.4 GHz radio sends: four
 * 0x00 preamble bytes, SFD 0x7A, the PHY length byte, the MPDU, and the
 * 802.15.4 FCS (ITU-T CRC-16, bit-reversed as the CC2538 model computes it,
 * so frames from either verify on the other). */

/* CMD_IEEE_RX rxConfig @15 */
#define IRX_FLUSH_CRC   (1u << 0)
#define IRX_FLUSH_IGN   (1u << 1)
#define IRX_INC_PHYHDR  (1u << 2)
#define IRX_INC_CRC     (1u << 3)
#define IRX_APP_RSSI    (1u << 4)
#define IRX_APP_CORRCRC (1u << 5)
#define IRX_APP_SRCIND  (1u << 6)
#define IRX_APP_TS      (1u << 7)
/* frameFiltOpt @24 */
#define FFO_FILT_EN     (1u << 0)
#define FFO_AUTOACK_EN  (1u << 2)
#define FFO_AUTOPEND_EN (1u << 4)
#define FFO_DEFAULT_PEND (1u << 5)
#define FFO_PAN_COORD   (1u << 7)

/* Correlation reported for a clean frame (status bits 5:0; Contiki takes
 * it as the LQI). The modem's value is not modelled. */
#define IEEE_GOOD_CORR  50

static uint32_t ieee_channel_khz(int ch) {
    return 2405000u + 5000u * (uint32_t)(ch - 11);
}

static void ieee_fcs(const uint8_t *mpdu, int n, uint8_t out[2]) {
    uint16_t crc = 0;
    for (int i = 0; i < n; i++) crc = ieee802154_crc_add_bitrev(crc, mpdu[i]);
    out[0] = ieee802154_bitrev((uint8_t)(crc >> 8));
    out[1] = ieee802154_bitrev((uint8_t)crc);
}

static void ieee_rx_begin(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s) {
    uint32_t op = s->addr;
    /* CMD_IEEE_RX.channel @14: 11..26 retunes at start, 0 keeps the
     * synthesizer where CMD_FS left it. */
    uint8_t ch = rd8(rfc, op + 14);
    if (ch >= 11 && ch <= 26) {
        rfc->freq_khz = ieee_channel_khz(ch);
        rfc->synth_ok = true;
        push_channel(rfc);
    }
    /* Filter and CCA configuration is latched here; CMD_IEEE_MOD_FILT /
     * MOD_CCA change the latched copy, as on the CPE. */
    rfc->ieee.filt_opt    = rd16(rfc, op + 24);
    rfc->ieee.frame_types = rd8(rfc, op + 26);
    rfc->ieee.cca_opt     = rd8(rfc, op + 27);
    rfc->ieee.cca_thr     = (int8_t)rd8(rfc, op + 28);
    rfc->ieee.ext_addr    = (uint64_t)rd32(rfc, op + 40) | ((uint64_t)rd32(rfc, op + 44) << 32);
    rfc->ieee.short_addr  = rd16(rfc, op + 48);
    rfc->ieee.pan_id      = rd16(rfc, op + 50);
    rfc->rx.active = true;
    rfc->rx.op = op;
    rfc->rx.state = RX_HUNT;
    rfc->rx.shift = 0;
    uint32_t q = rd32(rfc, op + 16);
    uint32_t e = q ? rd32(rfc, q) : 0;
    if (e && rd8(rfc, e + 4) == DE_PENDING) wr8(rfc, e + 4, DE_ACTIVE);
    uint8_t et = rd8(rfc, op + 55) & 0x0F;
    if (et == TRIG_ABSTIME || et == TRIG_REL_START) {
        uint32_t t = rd32(rfc, op + 56);
        int64_t d = (et == TRIG_REL_START) ? (int64_t)t * 250
                              : (int64_t)(int32_t)(t - rat_now(rfc)) * 250;
        s->phase = 1;
        op_after(rfc, s, d > 0 ? d : 0);
    } else {
        s->phase = 2;
    }
    RTRC(rfc, "IEEE RX ch %u, pan 0x%04x short 0x%04x filt 0x%04x", ch,
         rfc->ieee.pan_id, rfc->ieee.short_addr, rfc->ieee.filt_opt);
}

static void ieee_emit(cc2650_rfc_t *rfc, const uint8_t *mpdu, int len) {
    void *user = rfc->tx_user;
    if (!rfc->tx_cb) return;
    for (int i = 0; i < IEEE802154_PREAMBLE_LEN; i++) rfc->tx_cb(user, 0x00);
    rfc->tx_cb(user, IEEE802154_SFD);
    rfc->tx_cb(user, (uint8_t)len);
    for (int i = 0; i < len; i++) rfc->tx_cb(user, mpdu[i]);
}

/* CMD_IEEE_TX: txOpt @14 (bIncludePhyHdr [0], bIncludeCrc [1],
 * payloadLenMsb [7:3]), payloadLen @15, pPayload @16, timeStamp @20. */
static void ieee_tx_emit(cc2650_rfc_t *rfc, cc2650_rfc_op_t *s, int64_t *air_ns) {
    uint32_t op = s->addr;
    uint8_t opt = rd8(rfc, op + 14);
    int plen = rd8(rfc, op + 15) | ((opt >> 3) << 8);
    uint32_t pp = rd32(rfc, op + 16);
    uint8_t mpdu[IEEE_MAX_PSDU + 2];
    int off = (opt & 1u) ? 1 : 0;              /* PHY length supplied by the host */
    int n = plen - off;
    if (n < 0) n = 0;
    if (n > IEEE_MAX_PSDU) n = IEEE_MAX_PSDU;
    for (int i = 0; i < n; i++) mpdu[i] = rd8(rfc, pp + (uint32_t)(off + i));
    int len = n;
    if (!(opt & 2u)) {                          /* the core appends the FCS */
        if (len > IEEE_MAX_PSDU - 2) len = IEEE_MAX_PSDU - 2;
        ieee_fcs(mpdu, len, &mpdu[len]);
        len += 2;
    }
    int64_t sfd_end = now_ns(rfc) + (int64_t)(IEEE802154_PREAMBLE_LEN + 1) * IEEE_BYTE_NS;
    wr32(rfc, op + 20, rat_at(rfc, sfd_end));
    *air_ns = (int64_t)(IEEE802154_PHY_HEADER_BYTES + len) * IEEE_BYTE_NS;
    RTRC(rfc, "IEEE TX %d-byte MPDU (FCF 0x%02x%02x seq %u)", len,
         len > 1 ? mpdu[1] : 0, mpdu[0], len > 2 ? mpdu[2] : 0);
    ieee_emit(rfc, mpdu, len);
}

static void ieee_ack_cb(void *user, cpu_event_t *ev) {
    (void)ev;
    cc2650_rfc_t *rfc = user;
    if (!rfc->booted) return;
    ieee_emit(rfc, rfc->ieee.ack_frame, 5);
    rfc->ieee.mute_until_ns = now_ns(rfc) +
        (int64_t)(IEEE802154_PHY_HEADER_BYTES + 5) * IEEE_BYTE_NS;
    uint32_t o = rd32(rfc, rfc->rx.op + 20);
    if (rfc->rx.active && o) wr8(rfc, o, (uint8_t)(rd8(rfc, o) + 1));   /* nTxAck */
    raise_cpe(rfc, IRQ_TX_ACK);
    RTRC(rfc, "IEEE auto-ACK seq %u sent", rfc->ieee.ack_frame[2]);
}

/* Frame filtering (TRM "Receive Operation / Frame Filtering"): frame type
 * enabled in frameTypes, version <= maxFrameVersion, and a destination
 * that is this node's PAN (or broadcast) and short/extended address (or
 * broadcast). Frames without a destination pass only to a PAN coordinator,
 * and beacons. */
static bool ieee_accept(cc2650_rfc_t *rfc, const uint8_t *m, int n) {
    uint16_t opt = rfc->ieee.filt_opt;
    if (!(opt & FFO_FILT_EN)) return true;
    if (n < 3) return false;
    uint16_t fcf = (uint16_t)(m[0] | (m[1] << 8));
    int type = fcf & 7, dmode = (fcf >> 10) & 3, ver = (fcf >> 12) & 3;
    if (!(rfc->ieee.frame_types & (1u << type))) return false;
    if (ver > ((opt >> 8) & 3)) return false;
    if (type == 2) return true;                 /* ACKs carry no addresses */
    int p = 3;
    if (dmode == 0) return type == 0 || (opt & FFO_PAN_COORD);
    if (n < p + 2) return false;
    uint16_t dpan = (uint16_t)(m[p] | (m[p + 1] << 8));
    p += 2;
    if (dpan != 0xFFFF && dpan != rfc->ieee.pan_id) return false;
    if (dmode == 2) {
        if (n < p + 2) return false;
        uint16_t d = (uint16_t)(m[p] | (m[p + 1] << 8));
        return d == 0xFFFF || d == rfc->ieee.short_addr;
    }
    if (dmode == 3) {
        if (n < p + 8) return false;
        uint64_t d = 0;
        for (int i = 7; i >= 0; i--) d = (d << 8) | m[p + i];
        return d == rfc->ieee.ext_addr;
    }
    return false;
}

static bool ieee_unicast(const uint8_t *m, int n) {
    if (n < 7) return false;
    uint16_t fcf = (uint16_t)(m[0] | (m[1] << 8));
    int dmode = (fcf >> 10) & 3;
    if (dmode == 2) return !(m[5] == 0xFF && m[6] == 0xFF);
    return dmode == 3;
}

static void ieee_rx_frame(cc2650_rfc_t *rfc) {
    int len = rfc->rx.n;                        /* MPDU incl. FCS */
    const uint8_t *m = rfc->rx.buf;
    uint8_t fcs[2];
    bool crc_ok = len >= 2;
    if (crc_ok) { ieee_fcs(m, len - 2, fcs); crc_ok = fcs[0] == m[len - 2] && fcs[1] == m[len - 1]; }
    int n = len >= 2 ? len - 2 : 0;             /* MPDU without FCS */
    int64_t frame_end = rfc->rx.last_byte_ns + IEEE_BYTE_NS;

    /* CMD_IEEE_RX_ACK waiting: a matching ACK ends it; the frame is still
     * the background RX's to filter and store. */
    if (rfc->ieee.ack_listen && crc_ok && n >= 3 && (m[0] & 7) == 2 &&
        m[2] == rfc->ieee.ack_seq) {
        cc2650_rfc_op_t *s = &rfc->fg;
        rfc->ieee.ack_listen = false;
        cc2650_cancel(rfc->soc, &s->ev);
        bool pend = (m[0] & 0x10) != 0;
        RTRC(rfc, "IEEE ACK seq %u received%s", m[2], pend ? " (pending)" : "");
        op_finish(rfc, s, pend ? IEEE_DONE_ACKPEND : IEEE_DONE_ACK, true, true);
    }
    if (!rfc->rx.active) return;

    uint32_t op = rfc->rx.op;
    uint8_t rxc = rd8(rfc, op + 15);
    uint32_t o = rd32(rfc, op + 20);
    if (!crc_ok) {
        rfc->stat_rx_crc_err++;
        if (o) wr8(rfc, o + 6, (uint8_t)(rd8(rfc, o + 6) + 1));          /* nRxNok */
        raise_cpe(rfc, IRQ_RX_NOK);
        if (rxc & IRX_FLUSH_CRC) return;
    }
    bool accept = crc_ok && ieee_accept(rfc, m, n);
    if (crc_ok && !accept) {
        if (o) wr8(rfc, o + 7, (uint8_t)(rd8(rfc, o + 7) + 1));          /* nRxIgnored */
        raise_cpe(rfc, IRQ_RX_IGNORED);
        if (rxc & IRX_FLUSH_IGN) return;
    }

    /* Auto-ACK an accepted unicast frame that asks for one, aTurnaroundTime
     * after its end. The pending bit is defaultPend (no source matching). */
    if (accept && (rfc->ieee.filt_opt & FFO_AUTOACK_EN) && (m[0] & 0x20) &&
        ((m[0] & 7) == 1 || (m[0] & 7) == 3) && ieee_unicast(m, n)) {
        uint8_t *a = rfc->ieee.ack_frame;
        a[0] = 0x02 | ((rfc->ieee.filt_opt & FFO_DEFAULT_PEND) ? 0x10 : 0);
        a[1] = 0x00;
        a[2] = m[2];
        ieee_fcs(a, 3, &a[3]);
        rfc->ieee.ack_ev.callback = ieee_ack_cb;
        rfc->ieee.ack_ev.user_data = rfc;
        cc2650_schedule_at(rfc->soc, &rfc->ieee.ack_ev, frame_end + IEEE_TURNAROUND_NS);
    }

    /* Store: [len][PHY hdr][MPDU][FCS][RSSI][corr/CRC status][src idx][timestamp]. */
    uint32_t q = rd32(rfc, op + 16);
    uint32_t e = q ? rd32(rfc, q) : 0;
    uint8_t est = e ? rd8(rfc, e + 4) : 0xFF;
    int lensz = e ? (rd8(rfc, e + 5) >> 2) & 3 : 0;
    int cap = e ? rd16(rfc, e + 6) : 0;
    int total = ((rxc & IRX_INC_PHYHDR) ? 1 : 0) + n + ((rxc & IRX_INC_CRC) ? 2 : 0) +
                ((rxc & IRX_APP_RSSI) ? 1 : 0) + ((rxc & IRX_APP_CORRCRC) ? 1 : 0) +
                ((rxc & IRX_APP_SRCIND) ? 1 : 0) + ((rxc & IRX_APP_TS) ? 4 : 0);
    if (!e || (est != DE_PENDING && est != DE_ACTIVE && est != DE_BUSY) ||
        lensz + total > cap) {
        rfc->stat_rx_buf_full++;
        if (o) wr8(rfc, o + 8, (uint8_t)(rd8(rfc, o + 8) + 1));          /* nRxBufFull */
        raise_cpe(rfc, IRQ_RX_BUF_FULL);
        RTRC(rfc, "IEEE RX buffer full (entry 0x%08x status %u)", e, est);
        return;            /* IEEE RX keeps running; the frame is lost */
    }
    /* Timestamp: the end of the SFD, as-is. Contiki's cc26x0-cc13x0 rf-core
     * port consumes the reported timestamp without correction
     * (RAT_TIMESTAMP_OFFSET_2_4_GHZ = 0, rf-core/ieee-mode.c) and rf-core.c
     * states the reported value already "refers to the end of the SFD"
     * (captured at SFD-found, adjusted by syncTimeAdjust). */
    uint32_t ts = rat_at(rfc, rfc->rx.sync_end_ns);
    uint32_t d = entry_data(rfc, e);
    if (lensz == 1) wr8(rfc, d, (uint8_t)total);
    else if (lensz == 2) wr16(rfc, d, (uint16_t)total);
    d += (uint32_t)lensz;
    if (rxc & IRX_INC_PHYHDR) wr8(rfc, d++, (uint8_t)len);
    for (int i = 0; i < n; i++) wr8(rfc, d++, m[i]);
    if (rxc & IRX_INC_CRC) { wr8(rfc, d++, m[len - 2]); wr8(rfc, d++, m[len - 1]); }
    if (rxc & IRX_APP_RSSI) wr8(rfc, d++, (uint8_t)rfc->rx.rssi);
    if (rxc & IRX_APP_CORRCRC)
        wr8(rfc, d++, (uint8_t)((crc_ok ? IEEE_GOOD_CORR : 0) | (accept ? 0 : 0x40) |
                                (crc_ok ? 0 : 0x80)));
    if (rxc & IRX_APP_SRCIND) wr8(rfc, d++, 0xFF);
    if (rxc & IRX_APP_TS) { wr32(rfc, d, ts); d += 4; }
    wr8(rfc, e + 4, DE_FINISHED);
    uint32_t next = rd32(rfc, e);
    wr32(rfc, q, next);
    if (next && rd8(rfc, next + 4) == DE_PENDING) wr8(rfc, next + 4, DE_ACTIVE);
    if (o && crc_ok) {
        /* rfc_ieeeRxOutput: nRxBeacon @1, nRxData @2, nRxAck @3, nRxMacCmd @4. */
        int type = m[0] & 7;
        if (type <= 3) wr8(rfc, o + 1 + (uint32_t)type, (uint8_t)(rd8(rfc, o + 1 + (uint32_t)type) + 1));
    }
    rfc->stat_rx_ok++;
    /* RX_OK / RX_NOK / RX_IGNORED are mutually exclusive (TRM Table 23-80):
     * RX_NOK was raised above on a CRC error, RX_IGNORED above on a filtered-out
     * frame. Only an accepted frame (CRC OK, bIgnore = 0) raises RX_OK here. */
    raise_cpe(rfc, (accept ? IRQ_RX_OK : 0) | IRQ_RX_ENTRY_DONE);
    RTRC(rfc, "IEEE RX %d bytes seq %u -> entry 0x%08x%s", n, n > 2 ? m[2] : 0, e,
         accept ? "" : " (ignored)");
}

static void ieee_rx_byte(cc2650_rfc_t *rfc, uint8_t byte, int8_t rssi) {
    int64_t t = now_ns(rfc);
    if (t < rfc->ieee.mute_until_ns) return;    /* own ACK on air */
    rfc->rx.last_byte_ns = t;
    switch (rfc->rx.state) {
    case RX_HUNT:
        /* Preamble zeros then the SFD. */
        if (byte == 0x00) {
            if (rfc->rx.shift < 8) rfc->rx.shift++;
        } else if (byte == IEEE802154_SFD && rfc->rx.shift >= 2) {
            rfc->rx.state = RX_LEN;
            rfc->rx.rssi = rssi;
            rfc->rx.sync_end_ns = t + IEEE_BYTE_NS;
            rfc->hwifg |= HWIRQ_MDMSOFT;
            update_irqs(rfc);
        } else {
            rfc->rx.shift = 0;
        }
        return;
    case RX_LEN:
        rfc->rx.n = byte & 0x7F;
        rfc->rx.got = 0;
        if (rfc->rx.n < 2) { rfc->rx.state = RX_HUNT; rfc->rx.shift = 0; return; }
        rfc->rx.state = RX_PAYLOAD;
        return;
    case RX_PAYLOAD:
        rfc->rx.buf[rfc->rx.got++] = byte;
        if (rfc->rx.got < rfc->rx.n) return;
        rfc->rx.state = RX_HUNT;
        rfc->rx.shift = 0;
        ieee_rx_frame(rfc);
        {   /* a graceful CMD_STOP waits for the frame in reception */
            cc2650_rfc_op_t *s = &rfc->bg;
            if (rfc->rx.active && s->stop_req && s->addr == rfc->rx.op)
                rx_stop(rfc, s, false);
        }
        return;
    default:
        rfc->rx.state = RX_HUNT;
        rfc->rx.shift = 0;
        return;
    }
}

void cc2650_rfc_receive_byte(cc2650_rfc_t *rfc, uint8_t byte, int8_t rssi) {
    if (trace_level() > 1)
        RTRC(rfc, "byte %02x rssi %d booted %d rx %d state %d", byte, rssi,
             rfc->booted, rfc->rx.active, rfc->rx.state);
    if (!rfc->booted) return;
    if (rfc->rx.active && !rfc->ieee.bg_suspended)
        ieee_rx_byte(rfc, byte, rssi);
}

/* The bus saw the stream stop mid-frame (collision, sender gone): abandon
 * the frame as the modem's lost-sync detection would. */
void cc2650_rfc_rx_stall(cc2650_rfc_t *rfc) {
    if (rfc->rx.state == RX_HUNT) return;
    RTRC(rfc, "IEEE RX stalled mid-frame, dropped");
    rfc->rx.state = RX_HUNT;
    rfc->rx.shift = 0;
}

/* CMD_IEEE_CCA_REQ: currentRssi @2, maxRssi @3, ccaInfo @4 (ccaState [1:0]
 * 0 idle / 1 busy / 2 invalid, ccaEnergy [3:2], ccaCorr [5:4], ccaSync [6]).
 * Energy compares the channel RSSI with the latched ccaRssiThr; correlation
 * and sync follow a frame being received (no partial-correlation model).
 * ccaState combines them per ccaOpt: CorrOp [3] = 1 makes correlation count
 * only together with energy, SyncOp [4] = 0 makes sync busy on its own. */
/* The receiver's CCA verdict per its latched ccaOpt: 0 idle, 1 busy,
 * 2 invalid (no IEEE RX listening). *info gets ccaInfo's sub-fields. */
static int ieee_cca_state(cc2650_rfc_t *rfc, int64_t span_ns, int8_t *rssi,
                          uint8_t *info) {
    if (!rfc->rx.active || rfc->ieee.bg_suspended) {
        *rssi = (int8_t)0x80;
        *info = 0x2 | (0x2 << 2) | (0x2 << 4);
        return 2;
    }
    int8_t r = current_rssi_over(rfc, span_ns);
    bool syncing = rfc->rx.state != RX_HUNT;
    uint8_t opt = rfc->ieee.cca_opt;
    int energy = (opt & 1u) ? (r > rfc->ieee.cca_thr) : 0;
    int corr   = (opt & 2u) ? (syncing || r > rfc->ieee.cca_thr) : 0;
    int sync   = (opt & 4u) ? syncing : 0;
    bool busy  = ((opt & 8u) ? (energy && corr) : (energy || corr)) || sync;
    *rssi = r;
    *info = (uint8_t)((busy ? 1 : 0) | (energy << 2) | (corr << 4) | (sync << 6));
    return busy ? 1 : 0;
}

static uint32_t ieee_cca_req(cc2650_rfc_t *rfc, uint32_t addr) {
    int8_t r;
    uint8_t info;
    ieee_cca_state(rfc, 0, &r, &info);
    wr8(rfc, addr + 2, (uint8_t)r);
    wr8(rfc, addr + 3, (uint8_t)r);
    wr8(rfc, addr + 4, info);
    return CMDSTA_DONE;
}

/* ============================================================
 * Doorbell: direct and immediate commands
 * ============================================================ */

/* The RSSI the receiver measures over the last span_ns: the frame it is
 * receiving, else the strongest transmission on the channel (the bus's
 * channel energy), else the noise floor. */
static int8_t current_rssi_over(cc2650_rfc_t *rfc, int64_t span_ns) {
    if (rfc->rx.active && rfc->rx.state != RX_HUNT) return rfc->rx.rssi;
    if (rfc->energy_cb) {
        int e = rfc->energy_cb(rfc->energy_user, 0, -1, span_ns);
        if (e > SIM_RADIO_NO_ENERGY) return (int8_t)(e > 127 ? 127 : e);
    }
    return RSSI_IDLE_DBM;
}

static int8_t current_rssi(cc2650_rfc_t *rfc) {
    return current_rssi_over(rfc, 0);
}

static uint32_t direct_cmd(cc2650_rfc_t *rfc, uint32_t cmdr) {
    uint16_t id = (uint16_t)(cmdr >> 16);
    switch (id) {
    case CMD_BUS_REQUEST:
    case CMD_PING:
    case CMD_RF_CLK_CTL:
        return CMDSTA_DONE;
    case CMD_START_RAT:
        rfc->rat_running = true;
        return CMDSTA_DONE;
    case CMD_GET_RSSI: {
        if (!rfc->rx.active) return (0x80u << 16) | CMDSTA_DONE;   /* RF_GET_RSSI_ERROR_VAL */
        return ((uint32_t)(uint8_t)current_rssi(rfc) << 16) | CMDSTA_DONE;
    }
    case CMD_STOP:
    case CMD_ABORT: {
        bool abort = (id == CMD_ABORT);
        for (int k = 0; k < 2; k++) {
            cc2650_rfc_op_t *s = k ? &rfc->fg : &rfc->bg;
            if (!s->addr) continue;
            if (rfc->rx.active && rfc->rx.op == s->addr) {
                rx_stop(rfc, s, abort);
            } else if (s->phase < 0) {                 /* not started yet */
                cc2650_cancel(rfc->soc, &s->ev);
                op_finish(rfc, s, abort ? ST_DONE_ABORT : ST_DONE_STOPPED, false, false);
            } else if (abort) {
                cc2650_cancel(rfc->soc, &s->ev);
                op_finish(rfc, s, ST_DONE_ABORT, false, false);
            } else {
                s->stop_req = true;                    /* ends after the current step */
            }
        }
        return CMDSTA_DONE;
    }
    default:
        RTRC(rfc, "unknown direct command 0x%04x", id);
        return CMDSTA_UNKNOWN_DIR_CMD;
    }
}

static uint32_t immediate_cmd(cc2650_rfc_t *rfc, uint32_t addr, uint16_t cmd) {
    switch (cmd) {
    case CMD_SET_TX_POWER:
    case CMD_SET_RAT_CMP:
    case CMD_UPDATE_FS:
        return CMDSTA_DONE;
    case CMD_IEEE_CCA_REQ:
        return ieee_cca_req(rfc, addr);
    case CMD_IEEE_MOD_FILT:
        /* newFrameFiltOpt @2, newFrameTypes @4: take effect on the running RX. */
        if (!rfc->rx.active) return CMDSTA_CONTEXT_ERROR;
        rfc->ieee.filt_opt = rd16(rfc, addr + 2);
        rfc->ieee.frame_types = rd8(rfc, addr + 4);
        return CMDSTA_DONE;
    case CMD_IEEE_MOD_CCA:
        if (!rfc->rx.active) return CMDSTA_CONTEXT_ERROR;
        rfc->ieee.cca_opt = rd8(rfc, addr + 2);
        rfc->ieee.cca_thr = (int8_t)rd8(rfc, addr + 3);
        return CMDSTA_DONE;
    case CMD_IEEE_STOP_FG:
    case CMD_IEEE_ABORT_FG:
        if (rfc->fg.addr) {
            cc2650_cancel(rfc->soc, &rfc->fg.ev);
            op_finish(rfc, &rfc->fg, cmd == CMD_IEEE_ABORT_FG ? IEEE_DONE_ABORT
                                                               : IEEE_DONE_STOPPED,
                      false, false);
        }
        return CMDSTA_DONE;
    default:
        RTRC(rfc, "unknown immediate command 0x%04x", cmd);
        return CMDSTA_UNKNOWN_CMD;
    }
}

static void doorbell(cc2650_rfc_t *rfc, uint32_t cmdr) {
    uint32_t sta;
    if (!rfc->booted) {
        sta = CMDSTA_CONTEXT_ERROR;
    } else if ((cmdr & 3u) == 1u) {
        sta = direct_cmd(rfc, cmdr);
    } else if ((cmdr & 3u) != 0 || cmdr == 0) {
        sta = CMDSTA_ILLEGAL_POINTER;
    } else {
        uint16_t cmd = rd16(rfc, cmdr);
        if (cmd & 0x0800) {
            /* Radio operation: accepted, runs asynchronously. */
            cc2650_rfc_op_t *s = slot_for(rfc, cmd);
            if (s->addr) {
                sta = CMDSTA_SCHEDULING_ERROR;
                RTRC(rfc, "radio op 0x%04x refused: slot busy with 0x%04x", cmd, s->cmd);
            } else {
                sta = CMDSTA_DONE;
                rfc->cmdsta = sta;
                rfc->ackifg = 1;
                op_start(rfc, s, cmdr);
                return;
            }
        } else {
            sta = immediate_cmd(rfc, cmdr, cmd);
        }
    }
    RTRC(rfc, "CMDR 0x%08x -> CMDSTA 0x%08x", cmdr, sta);
    rfc->cmdsta = sta;
    rfc->ackifg = 1;
}

/* ============================================================
 * Registers
 * ============================================================ */

uint32_t cc2650_rfc_pwr_read(cc2650_rfc_t *rfc, uint32_t off) {
    if ((off & ~3u) == 0)
        return (rfc->pwmclken | (rfc->rat_running ? PWM_RAT : 0)) >> ((off & 3u) * 8u);
    return 0;
}

void cc2650_rfc_pwr_write(cc2650_rfc_t *rfc, uint32_t off, uint32_t val) {
    if ((off & ~3u) != 0) return;
    uint32_t was = rfc->pwmclken;
    rfc->pwmclken = val & 0x7FFu;
    if (!(was & PWM_CPE) && (rfc->pwmclken & PWM_CPE) && !rfc->booted &&
        cc2650_rfc_domain_on(rfc->soc)) {
        /* PWMCLKEN.CPE takes effect immediately: the CPE is up and can
         * answer doorbell commands as soon as the clock is enabled. */
        rfc->booted = true;
        RTRC(rfc, "CPE booted");
        raise_cpe(rfc, IRQ_MODULES_UNLOCKED | IRQ_BOOT_DONE);
    }
    if (!(rfc->pwmclken & PWM_CPE) && was & PWM_CPE) {
        /* CPE clock gated: the radio CPU stops (RFCClockDisable /
         * RFCSynthPowerDown at power-down). */
        rfc->booted = false;
    }
    if (!(rfc->pwmclken & PWM_RAT) && (was & PWM_RAT)) rfc->rat_running = false;
}

uint32_t cc2650_rfc_dbell_read(cc2650_rfc_t *rfc, uint32_t off) {
    uint32_t v = 0;
    switch (off & ~3u) {
    case DB_CMDR:      v = 0; break;                  /* consumed at once */
    case DB_CMDSTA:    v = rfc->cmdsta; break;
    case DB_RFHWIFG:   v = rfc->hwifg; break;
    case DB_RFHWIEN:   v = rfc->hwien; break;
    case DB_RFCPEIFG:  v = rfc->cpeifg; break;
    case DB_RFCPEIEN:  v = rfc->cpeien; break;
    case DB_RFCPEISL:  v = rfc->cpeisl; break;
    case DB_RFACKIFG:  v = rfc->ackifg; break;
    case DB_SYSGPOCTL: v = rfc->sysgpoctl; break;
    }
    return v >> ((off & 3u) * 8u);
}

void cc2650_rfc_dbell_write(cc2650_rfc_t *rfc, uint32_t off, uint32_t val) {
    switch (off & ~3u) {
    case DB_CMDR:
        doorbell(rfc, val);
        cc2650_irq(rfc->soc, CC2650_IRQ_RFC_CMD_ACK);
        break;
    /* Interrupt flags: write 0 to clear, 1 has no effect (hw_rfc_dbell.h). */
    case DB_RFHWIFG:   rfc->hwifg &= val; break;
    case DB_RFCPEIFG:  rfc->cpeifg &= val; break;
    case DB_RFHWIEN:   rfc->hwien = val; update_irqs(rfc); break;
    case DB_RFCPEIEN:  rfc->cpeien = val; update_irqs(rfc); break;
    case DB_RFCPEISL:  rfc->cpeisl = val; update_irqs(rfc); break;
    case DB_RFACKIFG:  rfc->ackifg &= val & 1u; break;
    case DB_SYSGPOCTL: rfc->sysgpoctl = val; break;
    }
}

/* RFC_RAT: RATCNT at +0x04 (inc/hw_rfc_rat.h). */
uint32_t cc2650_rfc_rat_read(cc2650_rfc_t *rfc, uint32_t off) {
    if ((off & ~3u) == 0x04)
        return rat_now(rfc) >> ((off & 3u) * 8u);
    return 0;
}

/* ============================================================
 * Lifecycle
 * ============================================================ */

static void rfc_clear(cc2650_rfc_t *rfc) {
    cc2650_rfc_tx_fn cb = rfc->tx_cb;
    void *u0 = rfc->tx_user;
    sim_channel_energy_fn ecb = rfc->energy_cb;
    void *eu = rfc->energy_user;
    struct cc2650_soc *soc = rfc->soc;
    int ch = rfc->channel, nid = rfc->node_id;
    uint16_t lfsr = rfc->ieee.csma_lfsr;
    uint64_t st[5] = { rfc->stat_tx, rfc->stat_rx_ok, rfc->stat_rx_crc_err,
                       rfc->stat_rx_buf_full, rfc->stat_cmds };
    if (soc) {
        /* Every queued event: the queue is intrusive, so zeroing a queued
         * node below would cut the queue. */
        cc2650_cancel(soc, &rfc->bg.ev);
        cc2650_cancel(soc, &rfc->fg.ev);
        cc2650_cancel(soc, &rfc->ieee.ack_ev);
        cc2650_cancel(soc, &rfc->chain_ev);
    }
    memset(rfc, 0, sizeof(*rfc));
    rfc->soc = soc;
    rfc->tx_cb = cb; rfc->tx_user = u0;
    rfc->energy_cb = ecb; rfc->energy_user = eu;
    rfc->channel = ch; rfc->node_id = nid;
    rfc->stat_tx = st[0]; rfc->stat_rx_ok = st[1]; rfc->stat_rx_crc_err = st[2];
    rfc->stat_rx_buf_full = st[3]; rfc->stat_cmds = st[4];
    /* The backoff stream runs on across power cycles, as the TRNG's does
     * (cc13x2_soc.c): each power-up does not replay the same backoffs. */
    rfc->ieee.csma_lfsr = lfsr;
}

void cc2650_rfc_init(cc2650_rfc_t *rfc, struct cc2650_soc *soc) {
    memset(rfc, 0, sizeof(*rfc));
    rfc->soc = soc;
    rfc->channel = -1;
}

void cc2650_rfc_reset(cc2650_rfc_t *rfc) {
    rfc_clear(rfc);
}

/* Domain off: the RF core loses all state but its RAM (the patch area);
 * the radio stays tuned in the medium's view until it is next set. */
void cc2650_rfc_domain_changed(cc2650_rfc_t *rfc, bool on) {
    if (on) return;
    if (rfc->booted || rfc->bg.addr || rfc->fg.addr) RTRC(rfc, "RF core domain off");
    rfc_clear(rfc);
}

void cc2650_rfc_set_tx_listener(cc2650_rfc_t *rfc, cc2650_rfc_tx_fn cb,
                                void *user) {
    rfc->tx_cb = cb;
    rfc->tx_user = user;
}

void cc2650_rfc_set_channel_energy_query(cc2650_rfc_t *rfc,
                                         sim_channel_energy_fn cb, void *user) {
    rfc->energy_cb = cb;
    rfc->energy_user = user;
}
