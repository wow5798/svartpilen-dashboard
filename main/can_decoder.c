#include "can_decoder.h"

static int16_t signed12(uint16_t value)
{
    value &= 0x0FFF;
    if ((value & 0x0800) != 0) {
        return (int16_t)(value - 0x1000);
    }
    return (int16_t)value;
}

bool can_decoder_process(const twai_message_t *message,
                         can_bus_snapshot_t *snapshot)
{
    if (message == NULL || snapshot == NULL || message->extd || message->rtr ||
        message->data_length_code != 8) {
        return false;
    }

    const uint8_t *d = message->data;

    switch (message->identifier) {
    case 0x120:
        snapshot->rpm_120 = ((uint16_t)d[0] << 8) | d[1];
        snapshot->throttle_raw = d[2];
        snapshot->kill_switch_run = (d[3] & 0x10) != 0;
        snapshot->throttle_map = d[4] & 0x01;
        snapshot->seen_120 = true;
        return true;

    case 0x129:
        snapshot->gear_129 = (d[0] >> 4) & 0x0F;
        snapshot->clutch_in = (d[0] & 0x08) != 0;
        snapshot->seen_129 = true;
        return true;

    case 0x12A:
        snapshot->throttle_open = (d[0] & 0x02) == 0;
        snapshot->requested_throttle_map = (d[1] & 0x40) >> 6;
        snapshot->seen_12a = true;
        return true;

    case 0x12B:
        snapshot->front_wheel_raw = ((uint16_t)d[0] << 8) | d[1];
        snapshot->rear_wheel_raw = ((uint16_t)d[2] << 8) | d[3];
        snapshot->tilt_raw = signed12(((uint16_t)d[5] << 4) | (d[6] >> 4));
        snapshot->lean_raw = signed12((((uint16_t)d[6] & 0x0F) << 8) | d[7]);
        snapshot->seen_12b = true;
        return true;

    case 0x290:
        snapshot->front_brake_raw = ((uint16_t)d[0] << 8) | d[1];
        snapshot->seen_290 = true;
        return true;

    case 0x450:
        snapshot->tc_button = (d[2] & 0x01) != 0;
        snapshot->seen_450 = true;
        return true;

    case 0x540:
        snapshot->rpm_540 = ((uint16_t)d[1] << 8) | d[2];
        snapshot->gear_540 = d[3] & 0x0F;
        snapshot->kickstand_up = (d[4] & 0x01) != 0;
        snapshot->kickstand_error = (d[4] & 0x80) != 0;
        snapshot->coolant_raw = ((uint16_t)d[6] << 8) | d[7];
        snapshot->seen_540 = true;
        return true;

    default:
        return false;
    }
}
