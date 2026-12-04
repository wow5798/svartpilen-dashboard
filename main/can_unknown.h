#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/*
 * Unknown-byte tracker for on-bike CAN exploration.
 *
 * Watches every byte of the seven known frames that the decoder does
 * not fully consume (42 of 56 bytes), and keeps CUR / MIN / MAX / change
 * count for each. Partly decoded bytes are tracked whole: their
 * undecoded bits are what this screen is for. Bytes asserted "always 0"
 * in the Enduro-based source are tracked too: that was never verified
 * on the Svartpilen, and 0x540 is multiplexed on this bike, so its
 * D0 / D1 / D5-D7 are genuinely unexamined. The only bytes not tracked
 * are the fully decoded ones (0x120 D0-D2, 0x129 D0, 0x12B D0-D3 and
 * D5-D7, 0x290 D0-D1, 0x540 D2). Note the D7 bytes of 0x120 / 0x129 are
 * known cycling counters: their rows change constantly by design.
 *
 * Frames with any other ID are counted in the "other IDs" list, which
 * is where a dash-originated frame (for example a fuel level broadcast,
 * if one exists) would show up.
 *
 * Fed by the can_bus frame observer, so every received frame is counted
 * at full bus rate, not at the UI refresh rate. MIN/MAX reset on
 * can_unknown_reset(), and automatically after 10 s of CAN silence
 * (end of a ride leg).
 */
esp_err_t can_unknown_start(void);

#define CAN_UNKNOWN_TRACKED_COUNT 42
#define CAN_UNKNOWN_OTHER_MAX     16

typedef struct {
    uint16_t id;            /* CAN ID of the frame */
    uint8_t index;          /* byte position within the frame */
    bool seen;
    uint8_t cur;
    uint8_t min;
    uint8_t max;
    uint32_t changes;       /* value changes observed */
    uint32_t last_change_ms;
} can_unknown_byte_t;

typedef struct {
    uint16_t id;
    uint32_t count;
} can_unknown_id_t;

typedef struct {
    can_unknown_byte_t bytes[CAN_UNKNOWN_TRACKED_COUNT];
    can_unknown_id_t other_ids[CAN_UNKNOWN_OTHER_MAX];
    int other_count;
    uint32_t frames_per_sec;
    uint32_t total_frames;
    bool can_active;        /* a frame arrived within the last second */
} can_unknown_view_t;

void can_unknown_get(can_unknown_view_t *view);

/* Resets MIN/MAX and the change counters (CUR is kept, MIN/MAX restart
   from it) and clears the other-ID list. Thread-safe. */
void can_unknown_reset(void);
