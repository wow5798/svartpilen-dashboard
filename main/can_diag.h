#pragma once

#include "driver/twai.h"

/*
 * Diagnostic CAN change log (CONFIG_SVARTPILEN_CAN_DIAG_LOG).
 *
 * Logs, per CAN ID (0x540 / 0x541 also per D0 mux), the frame whenever a
 * byte changes, at most every 300 ms per ID, from its own low-priority
 * task: the CAN RX task only updates a table. Bytes that are already
 * decoded and change continuously (RPM, throttle, wheel speed, coolant)
 * and the D7 counters do not trigger a line, so a rider action (brake,
 * side stand, clutch...) stands out. Read-only, like all CAN code here.
 */

/* Called from the CAN RX task for every received non-RTR frame. */
void can_diag_record(const twai_message_t *message);

/* Starts the logging task. */
void can_diag_start(void);
