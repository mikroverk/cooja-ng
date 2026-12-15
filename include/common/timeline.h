/*
 * Simulation timeline event logger
 *
 * Records timestamped state transitions (radio, LEDs, packets) in a
 * ring buffer for UI visualization and post-mortem analysis.
 */
#ifndef TIMELINE_H
#define TIMELINE_H

#include <stdint.h>

/* Event types — matches Cooja Classic timeline semantics */
typedef enum {
    TL_RADIO_OFF  = 0,   /* Radio transceiver off (white) */
    TL_RADIO_ON   = 1,   /* Radio on, listening (gray) */
    TL_RADIO_TX   = 2,   /* Transmitting (blue) */
    TL_RADIO_RX   = 3,   /* Receiving data (green) */
    TL_RADIO_INTF = 4,   /* Interference / collision (red) */
    TL_LED_ON     = 5,   /* LED turned on */
    TL_LED_OFF    = 6,   /* LED turned off */
    TL_RF_FRAME   = 7,   /* Complete RF frame TX or RX */
    TL_LOG        = 8,   /* Console log line */
} tl_event_type_t;

/* Single timeline event */
typedef struct {
    int64_t  time_ns;     /* Simulation time in nanoseconds */
    uint16_t node_id;     /* Node index (< SIM_MAX_NODES; was uint8_t, which wrapped at 256) */
    uint8_t  type;        /* tl_event_type_t */
    uint8_t  value;       /* LED number, radio state, etc. */
    uint8_t  extra_len;   /* Length of extra data (packet summary, log line) */
    char     extra[128];  /* Extra string data */
    uint32_t frame_seq;   /* TL_RF_FRAME: nonzero when its bytes were kept
                           * (tl_frame_bytes looks them up) */
    /* TODO(dual-radio): radio events assume one radio per node. To support
     * a CC2538DK with an external CC2420, add a `radio_idx` byte and key
     * the UI's per-node row layout on (node_id, radio_idx). The
     * tl_radio_event/tl_frame_event helpers will need a radio_idx
     * parameter; default 0 for existing call sites. */
} tl_event_t;

/* Ring buffer capacity */
#define TL_MAX_EVENTS 65536

/* Frame bytes ride beside the events in a smaller ring of their own: the UI
 * takes them with the next delta, so they need outlive only a few ticks.
 * An event whose slot has since been reused just goes without. */
#define TL_FRAME_SLOTS 4096
#define TL_FRAME_MAX   202   /* a capture's longest: a sub-GHz MAC frame of the
                              * bus's RADIO_BUS_SUBGHZ_MAX_LEN (200) + FCS */

/* Timeline instance */
typedef struct {
    tl_event_t events[TL_MAX_EVENTS];
    int head;            /* Oldest event index */
    int count;           /* Number of events in buffer */
    int new_count;       /* Events since last flush (for UI delta) */
    int enabled;         /* 1 = recording events */
    uint32_t frame_next; /* frame_seq of the next frame kept (from 1) */
    uint32_t frame_seq_at[TL_FRAME_SLOTS];
    uint8_t  frame_len[TL_FRAME_SLOTS];
    uint8_t  frame_bytes[TL_FRAME_SLOTS][TL_FRAME_MAX];
} timeline_t;

/* Initialize timeline */
void tl_init(timeline_t *tl);

/* Record events */
void tl_radio_event(timeline_t *tl, int node_id, int64_t time_ns,
                    tl_event_type_t type);
void tl_led_event(timeline_t *tl, int node_id, int64_t time_ns,
                  int led_num, int on);
void tl_frame_event(timeline_t *tl, int node_id, int64_t time_ns,
                    int is_tx, const char *summary);
/* As tl_frame_event, keeping the frame's bytes (the MAC frame and its FCS,
 * as a capture records it) for the UI's dissector; bytes may be NULL. */
void tl_frame_event_bytes(timeline_t *tl, int node_id, int64_t time_ns,
                          int is_tx, const char *summary,
                          const uint8_t *bytes, int len);
/* A frame event's kept bytes and their length, or NULL once its slot has
 * been reused (or none were kept). */
const uint8_t *tl_frame_bytes(const timeline_t *tl, const tl_event_t *ev, int *len);
void tl_log_event(timeline_t *tl, int node_id, int64_t time_ns,
                  const char *line);

/*
 * Get new events since last call to tl_flush_new().
 * Returns pointer to internal array and sets *count.
 * Caller must process before next tl_ call.
 */
const tl_event_t *tl_get_new(timeline_t *tl, int *count);

/* Mark all current events as "sent" (resets new_count) */
void tl_flush_new(timeline_t *tl);
/* Mark the oldest n new events as sent; the rest stay new. */
void tl_flush_count(timeline_t *tl, int n);

/*
 * Serialize new timeline events to JSON array string.
 * Caller must free() returned string.
 * Does NOT reset new_count — caller must call tl_flush_new().
 */
char *tl_events_to_json(timeline_t *tl);

/*
 * Serialize ALL events in the ring buffer to JSON array string.
 * Used for full-state sync on client connect/reload.
 * Caller must free() returned string.
 */
char *tl_all_events_to_json(timeline_t *tl);

#endif /* TIMELINE_H */
