#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/twai.h"
#include "esp_err.h"

typedef enum {
    CAN_BUS_STOPPED = 0,
    CAN_BUS_LISTENING,
    CAN_BUS_ERROR,
    CAN_BUS_BUS_OFF,
} can_bus_state_t;

/* Called from the CAN RX task only when the state changes.
   The callback must not block and must not call LVGL. */
typedef void (*can_bus_status_callback_t)(can_bus_state_t state);

typedef struct {
    /* 0x120 D0-D1 big-endian RPM candidate. Updated only by non-zero values;
       zero frames do not overwrite the last valid value. */
    uint16_t rpm_120;
    uint16_t front_wheel_raw;
    uint16_t rear_wheel_raw;
    uint16_t front_brake_raw;
    /* 0x540 D2, only from frames with D0 == 0x04. Raw value, no scaling. */
    uint16_t coolant_raw;     /* 0x540 D0 == 0x02, D6-D7 BE, 0.1 degC */
    /* 0x129 D0 upper nibble. 0 = N, 1..6 = gear. */
    uint8_t gear_129;
    /* 0x120 D2 throttle candidate. Raw value 0-255, no scaling. */
    uint8_t throttle_raw;
    uint8_t throttle_map;
    uint8_t requested_throttle_map;
    bool kill_switch_run;
    bool clutch_in;
    bool throttle_open;
    bool kickstand_up;
    bool kickstand_error;
    bool tc_button;
    int16_t tilt_raw;
    int16_t lean_raw;
    bool seen_120;
    bool seen_129;
    bool seen_12a;
    bool seen_12b;
    bool seen_290;
    bool seen_450;
    bool seen_540;
    bool seen_rpm_nonzero;
    bool seen_coolant;
    uint32_t last_rx_120_ms;
    uint32_t last_rx_129_ms;
    uint32_t last_rx_12a_ms;
    uint32_t last_rx_12b_ms;
    uint32_t last_rx_290_ms;
    uint32_t last_rx_450_ms;
    uint32_t last_rx_540_ms;
    uint32_t last_rpm_nonzero_ms;
    uint32_t last_coolant_ms;
} can_bus_snapshot_t;

esp_err_t can_bus_start(can_bus_status_callback_t status_callback);
bool can_bus_get_snapshot(can_bus_snapshot_t *snapshot);

/* Optional observer for every received non-RTR frame, known and unknown
   IDs alike. Called from the CAN RX task: it must be fast, must not
   block, and must not call LVGL. Register before can_bus_start() to see
   every frame; registering later only misses the first frames. */
typedef void (*can_bus_frame_observer_t)(const twai_message_t *message);
void can_bus_set_frame_observer(can_bus_frame_observer_t observer);
