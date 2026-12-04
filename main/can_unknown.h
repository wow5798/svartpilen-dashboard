#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/*
 * Unknown-byte tracker for on-bike CAN exploration.
 *
 * Watches the bytes of the seven known frames that CAN_DATASHEET.md does
 * not fully decode (the partly decoded bytes are included on purpose:
 * their undecoded bits are what this screen is for), and keeps CUR /
 * MIN / MAX / change count for each. Frames with any other ID are
 * counted in the "other IDs" list, which is where a dash-originated
 * frame (for example a fuel level broadcast, if one exists) would show
 * up.
 *
 * Fed by the can_bus frame observer, so every received frame is counted
 * at full bus rate, not at the UI refresh rate. MIN/MAX reset on
 * can_unknown_reset(), and automatically after 10 s of CAN silence
 * (end of a ride leg). The D7 bytes of 0x120 / 0x129 are known cycling
 * counters and are not tracked.
 */
esp_err_t can_unknown_start(void);

#define CAN_UNKNOWN_TRACKED_COUNT 18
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
