/*
 * sim_runtime_t — the deterministic simulation kernel container.
 *
 * Phase 1 milestone 1 of the refactor in docs/design/refactor-plan.md.
 * This is the first slice: the struct bundles five things that the runner
 * currently keeps as file-scope globals.  No scheduling semantics or call
 * sites change in this milestone — the runner still drives the loop, and
 * existing globals (current_sim_ns, sim_eq, radio_medium) are aliased to
 * fields here so old code keeps compiling.
 *
 * Subsequent milestones (§3.15 in the plan) move call sites onto the
 * accessors / wrappers defined here.
 */
#ifndef SIM_RUNTIME_H
#define SIM_RUNTIME_H

#include <stdbool.h>
#include <stdint.h>

#include "radio_medium.h"
#include "sim_event_queue.h"
#include "sim_mote.h"
#include "sim_observer.h"
#include "sim_service.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Run/pause state.  Wired into the loop later — milestone 1 only defines it. */
typedef enum sim_run_state {
    SIM_RUN_STOPPED = 0,
    SIM_RUN_RUNNING,
    SIM_RUN_PAUSED,
    SIM_RUN_STOP_REQUESTED,
} sim_run_state_t;

struct sim_radio_bus;  /* see sim_radio_bus.h — owned storage lives with the runner until M10 */
struct sim_control;    /* see sim_control.h — the runner's describe/interface primitives */

/*
 * An external clock source — something outside csim that decides how far
 * simulation time advances.
 *
 * Normally csim owns its clock: the runner picks a horizon from the event
 * queue and the pump runs to it.  When a clock source is installed the
 * runner asks it for the horizon instead, which is what lets another
 * simulator (Renode's tick clock, a co-simulation coordinator, an FMI or
 * DCP master) keep its virtual time locked to csim's.
 *
 * next_horizon() returns the time to run to, which must be >= cur_ns, or -1
 * when the run is over (the master disconnected, or asked to stop).  It is
 * called in place of the runner's own horizon computation, so it may block
 * waiting for the master, and it is where a co-simulation service services
 * whatever else the master asks for in the meantime.
 *
 * Because it receives cur_ns, an implementation can also tell that the pump
 * stopped SHORT of the horizon it last returned — which is how a "run until
 * something happens" command (paired with sim_runtime_request_stop() from an
 * observer) reports its pause point.  And since csim's own next event time
 * is one sim_eq_peek_time() away, a discrete-event master can be told when
 * csim next needs to run rather than being made to guess a quantum.
 */
typedef struct sim_clock_source {
    int64_t (*next_horizon)(void *state, int64_t cur_ns);
    void    *state;
} sim_clock_source_t;

typedef struct sim_runtime {
    /* The five Phase 1 milestone 1 fields, in the order the plan lists them. */
    int64_t            now_ns;        /* current simulation time (ns)        */
    /* Wakeups requested for a time already passed are clamped to now_ns
     * (Cooja throws on scheduling in the past; we clamp, count, and warn
     * once) — see sim_schedule_mote_wakeup*().  A nonzero count after a
     * run is a bug in the caller, not a property of the scenario. */
    int64_t            past_wakeups_clamped;
    int64_t            end_ns;        /* run-until horizon (ns), 0 = unset   */
    sim_run_state_t    run_state;     /* lifecycle state, see enum above     */
    sim_event_queue_t  event_queue;   /* unified event queue                 */
    radio_medium_t     radio_medium;  /* per-node radio routing/policy       */
    struct sim_radio_bus *radio_bus;  /* RF routing state (M9.2)             */

    /* Per-mote slot generation counters — milestone 4.  Bumped on mote
     * remove/reboot via sim_runtime_bump_mote_generation().  The sim_schedule_*
     * wrappers stamp the current generation onto each event; dispatchers call
     * sim_runtime_event_is_current() to drop stale events.  Initial value is
     * 1, so legacy events with target_generation==0 (untracked) never match
     * the slot and are never dropped by the generation check — they are
     * dispatched as before. */
    uint32_t           mote_generation[SIM_EQ_MAX_NODES];

    /* Mote slot table — Phase 2 milestone 11.  Registered from the
     * runner's init_node() (covers reboots and dynamically added motes,
     * same pattern as radio-bus registration).  The kernel does not call
     * mote ops yet — dispatch stays runner-side until Phase 10; this
     * table makes motes *visible* to kernel-side code and gives the
     * runner one canonical handle per slot.  NULL = empty slot. */
    sim_mote_t        *motes[SIM_EQ_MAX_NODES];

    /* Observer subscribers — milestone 6.  Up to SIM_RUNTIME_MAX_OBSERVERS
     * services subscribe via sim_runtime_subscribe().  Fan-out happens in
     * sim_runtime_emit() in insertion order.  Empty array today; milestone
     * 7 wires timeline as the first subscriber. */
#define SIM_RUNTIME_MAX_OBSERVERS 16
    struct {
        sim_observer_callback_t cb;
        void                   *user;
    }                  observers[SIM_RUNTIME_MAX_OBSERVERS];
    int                observer_count;

    /* Service host — Phase 6 milestone 31 (§3.19).  An ordered table of
     * extracted services (timeline, PCAP, progress, …).  The host
     * subscribes ONE fan-out observer (sim_service_dispatch_event) that
     * walks these services' on_event, so a service does not consume an
     * observer slot of its own.  service_observer_handle is the slot of
     * that fan-out observer, or -1 when not yet subscribed.  See
     * sim_service.h / sim_service.c. */
    sim_service_slot_t services[SIM_RUNTIME_MAX_SERVICES];
    int                service_count;
    int                service_observer_handle;

    /* When true, the runner polls per-node radio state every loop iteration
     * and emits SIM_OBS_RADIO_STATE transitions.  Off by default (so headless
     * runs do no extra work and stay byte-identical); turned on by the live UI
     * or by loading any plugin — a duty-cycle / energy service consumes the
     * stream.  See sim_runtime_set_radio_state_tracking(). */
    bool               radio_state_tracking;

    /* When true, every frame sent and received is emitted as
     * SIM_OBS_PACKET_FRAME (with its bytes) even with no UI attached.  Off by default — headless
     * runs neither capture nor analyze frames for observers — and turned on
     * with radio_state_tracking when a plugin is attached: an overlay that
     * reads roles from the packets needs the frames.  See
     * sim_runtime_set_frame_events(). */
    bool               frame_events;

    /* When true, the node models report exact power-state transitions —
     * CPU mode (SIM_OBS_CPU_TRANSITION), radio state from the chip's own
     * state funnel stamped by the node's cycle clock (SIM_OBS_RADIO_STATE),
     * peripheral lanes (SIM_OBS_COMPONENT_STATE) and frame air times
     * (SIM_OBS_RADIO_AIRTIME).  Off by default and set only by a service
     * that asks (the energest plugin), so every other run — plugins
     * included — observes exactly what it did before.  The models only
     * observe: the simulation itself is the same with it on. */
    bool               power_states;

    /* Optional external clock source (see sim_clock_source_t).  NULL — the
     * default — means csim owns its own clock and nothing below changes. */
    const sim_clock_source_t *clock_source;

    /* Same-instant guard (see sim_runtime_set_spin_limit).  Simulated time
     * moves only when the pump pops an event later than the last one; a
     * node that keeps asking to run at the instant it is at stops it for
     * good, and the pump would never return.  spin_count counts the events
     * popped in a row at spin_time_ns, across pump calls; at spin_limit
     * (0 = off) the pump records the stall below and stops the run. */
    uint64_t           spin_limit;
    uint64_t           spin_count;
    int64_t            spin_time_ns;
    bool               stalled;       /* the guard ended the run          */
    sim_event_t        stall_event;   /* the event it would have popped   */

    /* Optional interrupt poll (see sim_runtime_set_interrupt_poll), asked
     * every SIM_RUNTIME_INTERRUPT_EVERY events inside the pump. */
    bool             (*interrupt_poll)(void *user);
    void              *interrupt_user;
    uint32_t           interrupt_countdown;

    /* Plugin UI panels (v3 csim_ui_ops): a small id→latest-JSON table a plugin
     * fills via sim_runtime_ui_publish_panel(); the websocket UI service
     * broadcasts them as a {"type":"panels"} frame.  Empty unless a plugin
     * publishes, so headless runs are unaffected. */
#define SIM_RUNTIME_MAX_PANELS 8
#define SIM_RUNTIME_PANEL_ID_LEN 32
    struct {
        char  id[SIM_RUNTIME_PANEL_ID_LEN];
        char *json;                 /* owned; replaced on re-publish */
    }                  ui_panels[SIM_RUNTIME_MAX_PANELS];
    int                ui_panel_count;
    bool               ui_panels_published;   /* some panel was, so an empty table is news */

    /* Plugin UI frames: unlike a panel (the latest value, re-sent and
     * re-recorded every tick), a frame is sent once — an append-only
     * stream for data that accumulates (the energest timeline bins).  The
     * websocket UI service drains the queue each tick into a
     * {"type":"frames"} message.  Queued only while ui_frames_wanted (a
     * live server is up); a full queue drops its oldest frame and counts
     * it (ui_frames_dropped: the energest summary prints it).  A recording
     * takes every frame as it is pushed instead (ui_frame_tap), so it never
     * loses one to a full queue: frames can be pushed faster than the UI
     * ticks (a frame_ms under the 100 ms tick). */
#define SIM_RUNTIME_MAX_FRAMES 64
    struct {
        char  id[SIM_RUNTIME_PANEL_ID_LEN];
        char *json;                 /* owned */
    }                  ui_frames[SIM_RUNTIME_MAX_FRAMES];
    int                ui_frame_head, ui_frame_count;
    int                ui_frames_dropped;
    bool               ui_frames_wanted;
    void             (*ui_frame_tap)(void *user, const char *id, const char *json);
    void              *ui_frame_tap_user;

    /* The runner's control bundle, set by sim_control_init(): how kernel
     * code that holds only the runtime (sim_fwvar) reaches a slot's image
     * and CPU interface.  NULL in a runtime with no runner behind it. */
    struct sim_control *control;

    /* Services whose end-of-run result failed (a cross-check, a file that
     * could not be written), counted by sim_runtime_note_service_failure:
     * the runner fails the run (exit 1) once the services are torn down. */
    int                service_failures;
} sim_runtime_t;

/* Zero-initialize the runtime; does NOT init the event queue or radio medium
 * — those have their own init functions called by the existing runner. */
void sim_runtime_init(sim_runtime_t *sim);

/* Release runtime-owned resources.  Safe to call on a zero-initialized
 * runtime. */
void sim_runtime_destroy(sim_runtime_t *sim);

/* Accessor for the current simulation time.  Milestone 2 makes this the
 * canonical reader. */
static inline int64_t sim_runtime_now_ns(const sim_runtime_t *sim) {
    return sim->now_ns;
}

/* Enable/disable per-node radio-state polling + SIM_OBS_RADIO_STATE emission
 * (see the radio_state_tracking field).  Idempotent; safe before the run. */
static inline void sim_runtime_set_radio_state_tracking(sim_runtime_t *sim,
                                                        bool on) {
    if (sim) sim->radio_state_tracking = on;
}
static inline bool sim_runtime_radio_state_tracking(const sim_runtime_t *sim) {
    return sim && sim->radio_state_tracking;
}

/* A service's result failed (it has printed why): the run fails. */
static inline void sim_runtime_note_service_failure(sim_runtime_t *sim) {
    if (sim) sim->service_failures++;
}
static inline int sim_runtime_service_failures(const sim_runtime_t *sim) {
    return sim ? sim->service_failures : 0;
}

/* Exact power-state streams (see power_states). */
static inline void sim_runtime_set_power_states(sim_runtime_t *sim, bool on) {
    if (sim) sim->power_states = on;
}
static inline bool sim_runtime_power_states(const sim_runtime_t *sim) {
    return sim && sim->power_states;
}

/* Emit sent and received frames to observers headless (see frame_events). */
static inline void sim_runtime_set_frame_events(sim_runtime_t *sim, bool on) {
    if (sim) sim->frame_events = on;
}
static inline bool sim_runtime_frame_events(const sim_runtime_t *sim) {
    return sim && sim->frame_events;
}

/* Publish/replace a named plugin UI panel (the v3 csim_ui_ops sink).  `json`
 * is copied; a NULL/empty id or a full table is ignored.  Cheap no-op effect
 * when no UI is attached (the value is just stored). */
void sim_runtime_ui_publish_panel(sim_runtime_t *sim, const char *id,
                                  const char *json);
/* Queue a UI frame (see ui_frames): `json` is copied.  Handed to the tap
 * first if one is set (a recording); not queued while no live UI wants
 * frames.  Returns whether the tap or the queue took it. */
bool sim_runtime_ui_push_frame(sim_runtime_t *sim, const char *id,
                               const char *json);
/* The queued frames as one JSON array [{"id":..,"data":..},...] and the
 * queue emptied; NULL when none are queued.  Caller frees. */
char *sim_runtime_ui_take_frames_json(sim_runtime_t *sim);
/* Withdraw a published panel (an overlay taken off); unknown ids are ignored. */
void sim_runtime_ui_remove_panel(sim_runtime_t *sim, const char *id);
/* Is a panel published under `id`?  Is there room for one more (a publish
 * to a full table is dropped)? */
bool sim_runtime_ui_has_panel(const sim_runtime_t *sim, const char *id);
bool sim_runtime_ui_panel_room(const sim_runtime_t *sim);
/* Build a malloc'd JSON object string {"<id>":<json>,...} of all published
 * panels: NULL if none was ever published, "{}" once the last one was
 * withdrawn (so the page and a recording drop it).  Caller frees. */
char *sim_runtime_ui_panels_json(const sim_runtime_t *sim);

/* ============================================================
 * Scheduling wrappers — Phase 1 milestone 3.
 *
 * Thin wrappers around the existing sim_eq_* API.  Same semantics, just
 * keyed on `sim_runtime_t *` so call sites speak the kernel API instead
 * of touching the event queue directly.  Inline so there's no extra call
 * overhead vs. the previous direct sim_eq_* calls.
 *
 * Coalescing rules (§3.8 of the refactor plan):
 *   - mote_wakeup:           one pending event per mote; reschedule replaces
 *   - mote_wakeup_if_earlier: only schedules if strictly earlier than the
 *                            existing pending wakeup for that mote
 *   - radio_byte:            never coalesced; multiple in flight allowed
 * ============================================================ */

void sim_schedule_mote_wakeup(sim_runtime_t *sim, int mote_index,
                              int64_t time_ns);

void sim_schedule_mote_wakeup_if_earlier(sim_runtime_t *sim, int mote_index,
                                          int64_t time_ns);

/* A payload-free time pin for the script engines (the shell's deadlines
 * and `at` queue, the JS engine's GENERATE_MSG instants): the pump lands
 * exactly on it and dispatch is a no-op.  Never coalesced, tied to no
 * mote slot, and clamped to now like a wakeup, so no engine can run the
 * clock backwards by pinning the past. */
void sim_schedule_test_action(sim_runtime_t *sim, int64_t time_ns);

void sim_schedule_radio_byte(sim_runtime_t *sim, int receiver_mote,
                             int sender_mote, uint8_t byte, int8_t rssi,
                             int64_t time_ns);

/* Radio-bus RF timer for receiver_mote (M9.5).  Not coalesced at the
 * queue level; the radio bus keeps one-pending-per-node bookkeeping
 * and re-arms lazily at fire time. */
void sim_schedule_radio_timer(sim_runtime_t *sim, int receiver_mote,
                              int64_t time_ns);

/* Drop every pending event targeting `mote_index` (wakeups + RX bytes).
 * Physical purge of the queue, used on mote remove / reboot together with
 * sim_runtime_bump_mote_generation().  Generation-aware dispatch
 * (sim_runtime_event_is_current) handles any late-scheduled stragglers. */
void sim_cancel_mote_events(sim_runtime_t *sim, int mote_index);

/* ============================================================
 * Mote slot generation — milestone 4.
 *
 * Each mote slot has a monotonic generation counter that bumps every time
 * the slot is removed/rebooted.  Events scheduled via the sim_schedule_*
 * wrappers carry the generation observed at schedule time
 * (target_generation in sim_event_t).  Dispatchers must call
 * sim_runtime_event_is_current() before executing a popped event and skip
 * any that no longer match.
 *
 * Generation 0 is reserved for "untracked" events scheduled directly via
 * sim_eq_* without going through the wrappers.  These are never dropped
 * by the check (the runner's pre-milestone-5 call sites still take this
 * path, so this is the compatibility escape).
 * ============================================================ */

/* Current generation for mote_index, or 0 if out of range. */
uint32_t sim_runtime_mote_generation(const sim_runtime_t *sim, int mote_index);

/* Bump the generation for mote_index.  Call this from node remove/reboot
 * paths so any stragglers (or future late-arriving events scheduled
 * pre-bump) get filtered at dispatch. */
void sim_runtime_bump_mote_generation(sim_runtime_t *sim, int mote_index);

/* True if `ev` should still be dispatched against its target mote slot.
 * Returns true for untracked (target_generation == 0) and for events
 * whose stamped generation still matches the slot. */
bool sim_runtime_event_is_current(const sim_runtime_t *sim,
                                   const sim_event_t *ev);

/* ============================================================
 * Mote slot table — Phase 2 milestone 11 (§3.16).
 *
 * Register/lookup of the kernel-facing mote object per slot.  Storage
 * for the sim_mote_t itself is owned by the registrant (the runner);
 * the runtime only keeps the pointer.  Re-registering a slot (reboot)
 * just overwrites the pointer.
 * ============================================================ */

/* Register `mote` at slot `mote_index`.  Pass NULL to clear the slot. */
void sim_runtime_register_mote(sim_runtime_t *sim, int mote_index,
                               sim_mote_t *mote);

/* The mote at slot `mote_index`, or NULL if empty/out of range. */
static inline sim_mote_t *sim_runtime_mote(sim_runtime_t *sim,
                                           int mote_index) {
    if (mote_index < 0 || mote_index >= SIM_EQ_MAX_NODES) return (sim_mote_t *)0;
    return sim->motes[mote_index];
}

/* ============================================================
 * Observer subscriptions — milestone 6.
 *
 * Services subscribe a `(callback, user)` pair.  On every kernel emission
 * the callback fires with a `const sim_observer_event_t *` whose payload
 * is stack-allocated by the emitter; callbacks must not retain it past
 * the call.  Callbacks must not re-enter kernel dispatch APIs (use
 * sim_runtime_request_stop() for graceful exit).
 *
 * Subscription order is fan-out order.  No priority, no filtering — a
 * service that only cares about LED events just ignores other kinds.
 * ============================================================ */

/* Subscribe.  Returns the subscriber index ≥ 0, or -1 if the table is
 * full.  Pass the returned index back to sim_runtime_unsubscribe(). */
int  sim_runtime_subscribe(sim_runtime_t *sim,
                            sim_observer_callback_t cb, void *user);

/* Unsubscribe.  Safe to call from inside a callback; the callback's own
 * slot becomes empty after the current emission loop completes. */
void sim_runtime_unsubscribe(sim_runtime_t *sim, int handle);

/* Emit one observer event.  Fan-out to every subscribed callback in
 * insertion order.  Safe to call with `observer_count == 0` — no-op.
 * The emitter retains ownership of `ev` and any pointed-to data; the
 * call returns before the event goes out of scope. */
void sim_runtime_emit(sim_runtime_t *sim, const sim_observer_event_t *ev);

/* ============================================================
 * Kernel event pump — milestone 10.
 *
 * sim_runtime_run_until() is the deterministic core loop (§3.7 of the
 * refactor plan): it pops events with time_ns <= end_ns in (time, seq)
 * order, advances now_ns to each event's exact time *before* popping
 * (callbacks observe the event time, matching Cooja's
 * getSimulationTime()), drops stale-generation events, and hands each
 * surviving event to `dispatch`.
 *
 * The runner still owns the outer horizon policy (UI pacing, service
 * polls, timed test actions) and calls the pump once per outer slice.
 * Event dispatch bodies stay runner-side until the Phase 2 mote vtable
 * exists; `dispatch` is that seam.
 *
 * On return, now_ns is left at the last dispatched event's time (or
 * unchanged if no event was due) — the caller advances it to its outer
 * horizon as before.  Honors sim_runtime_request_stop(): the pump
 * returns early and run_state stays SIM_RUN_STOP_REQUESTED so the
 * caller can break its outer loop.  It also returns early when the
 * same-instant guard trips (a stop, with sim_runtime_stalled() true) and
 * when the interrupt poll says so (run_state unchanged).
 * ============================================================ */

typedef void (*sim_event_dispatch_fn)(void *user, const sim_event_t *ev);

void sim_runtime_run_until(sim_runtime_t *sim, int64_t end_ns,
                           sim_event_dispatch_fn dispatch, void *user);

/* Request a graceful stop.  Safe from observer callbacks (the documented
 * alternative to re-entering kernel dispatch APIs): the pump finishes
 * the current event and returns. */
void sim_runtime_request_stop(sim_runtime_t *sim);

/* Install (or clear, with NULL) the external clock source.  The runtime does
 * not own it; it must outlive the run. */
void sim_runtime_set_clock_source(sim_runtime_t *sim,
                                  const sim_clock_source_t *cs);

/* The same-instant guard.  The default, SIM_RUNTIME_SPIN_LIMIT_DEFAULT, is
 * set by sim_runtime_init and can be overridden with the CSIM_SPIN_LIMIT
 * environment variable (0 turns the guard off).  When `limit` events in a
 * row are due at one instant, the pump does not pop the next one: it sets
 * `stalled`, records that event in `stall_event`, prints one line on
 * stderr and requests a stop.  The count is a pure function of the event
 * sequence, so where a run stalls is deterministic.  Legitimate bursts at
 * one instant are a few events per node; the default is far above them. */
#define SIM_RUNTIME_SPIN_LIMIT_DEFAULT 1000000ULL
void sim_runtime_set_spin_limit(sim_runtime_t *sim, uint64_t limit);

static inline bool sim_runtime_stalled(const sim_runtime_t *sim) {
    return sim->stalled;
}

/* An interrupt poll the pump calls every SIM_RUNTIME_INTERRUPT_EVERY events
 * (NULL clears it).  When it returns true the pump returns at once, before
 * its horizon and without changing run_state, so the caller's loop gets to
 * act on whatever the poll looked at (a wall-clock deadline, a Ctrl-C).  It
 * must not touch the simulation: it only decides whether the pump returns,
 * which cannot change what a run computes. */
#define SIM_RUNTIME_INTERRUPT_EVERY 4096u
void sim_runtime_set_interrupt_poll(sim_runtime_t *sim,
                                    bool (*poll)(void *user), void *user);

static inline bool sim_runtime_stop_requested(const sim_runtime_t *sim) {
    return sim->run_state == SIM_RUN_STOP_REQUESTED;
}

#ifdef __cplusplus
}
#endif

#endif /* SIM_RUNTIME_H */
