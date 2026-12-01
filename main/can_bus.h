#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    CAN_BUS_STOPPED = 0,
    CAN_BUS_LISTENING,
    CAN_BUS_ERROR,
    CAN_BUS_BUS_OFF,
} can_bus_state_t;

typedef void (*can_bus_status_callback_t)(can_bus_state_t state);

typedef struct {
    uint16_t rpm_540;
    uint16_t rpm_120;
    uint16_t front_wheel_raw;
    uint16_t rear_wheel_raw;
    uint16_t front_brake_raw;
    uint16_t coolant_raw;
    uint8_t throttle_raw;
    uint8_t gear_129;
    uint8_t gear_540;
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
    uint32_t last_rx_120_ms;
    uint32_t last_rx_129_ms;
    uint32_t last_rx_12a_ms;
    uint32_t last_rx_12b_ms;
    uint32_t last_rx_290_ms;
    uint32_t last_rx_450_ms;
    uint32_t last_rx_540_ms;
} can_bus_snapshot_t;

esp_err_t can_bus_start(can_bus_status_callback_t status_callback);
bool can_bus_get_snapshot(can_bus_snapshot_t *snapshot);
