#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/twai.h"
#include "can_bus.h"

/* Bit flags returned by can_decoder_process(). */
#define CAN_DECODE_NONE         0u
#define CAN_DECODE_FRAME        (1u << 0) /* Known ID, snapshot fields updated */
#define CAN_DECODE_RPM_NONZERO  (1u << 1) /* 0x120 carried a non-zero RPM candidate */
#define CAN_DECODE_COOLANT      (1u << 2) /* 0x540 D0 == 0x02 coolant frame */

/* Decodes one frame into snapshot. Pure function: no logging, no locking,
   no time access. Returns CAN_DECODE_* flags. */
uint32_t can_decoder_process(const twai_message_t *message,
                             can_bus_snapshot_t *snapshot);
