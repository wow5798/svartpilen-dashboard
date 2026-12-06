#include "can_decoder.h"

static int16_t signed12(uint16_t value)
{
    value &= 0x0FFF;
    if ((value & 0x0800) != 0) {
        return (int16_t)(value - 0x1000);
    }
    return (int16_t)value;
}

uint32_t can_decoder_process(const twai_message_t *message,
                             can_bus_snapshot_t *snapshot)
{
    if (message == NULL || snapshot == NULL || message->extd || message->rtr ||
        message->data_length_code != 8) {
        return CAN_DECODE_NONE;
    }

    const uint8_t *d = message->data;
    uint32_t flags = CAN_DECODE_FRAME;

    switch (message->identifier) {
    case 0x120: {
        /* RPM candidate: D0-D1 big-endian. Many frames carry zero; a zero
           frame must not overwrite the last valid value. */
        const uint16_t rpm = ((uint16_t)d[0] << 8) | d[1];
        if (rpm != 0) {
            snapshot->rpm_120 = rpm;
            snapshot->seen_rpm_nonzero = true;
            flags |= CAN_DECODE_RPM_NONZERO;
        }
        /* Throttle candidate: D2 raw, no scaling. Zero is a valid value
           (throttle closed), so every frame updates it. */
        snapshot->throttle_raw = d[2];
        snapshot->kill_switch_run = (d[3] & 0x10) != 0;
        snapshot->throttle_map = d[4] & 0x01;
        snapshot->seen_120 = true;
        return flags;
    }

    case 0x129:
        /* Gear: D0 upper nibble. Observed 0x08 = N, 0x18 = 1st. */
        snapshot->gear_129 = (d[0] >> 4) & 0x0F;
        snapshot->clutch_in = (d[0] & 0x08) != 0;
        snapshot->seen_129 = true;
        return flags;

    case 0x12A:
        snapshot->throttle_open = (d[0] & 0x02) == 0;
        snapshot->requested_throttle_map = (d[1] & 0x40) >> 6;
        snapshot->seen_12a = true;
        return flags;

    case 0x12B:
        snapshot->front_wheel_raw = ((uint16_t)d[0] << 8) | d[1];
        snapshot->rear_wheel_raw = ((uint16_t)d[2] << 8) | d[3];
        snapshot->tilt_raw = signed12(((uint16_t)d[5] << 4) | (d[6] >> 4));
        snapshot->lean_raw = signed12((((uint16_t)d[6] & 0x0F) << 8) | d[7]);
        snapshot->seen_12b = true;
        return flags;

    case 0x290:
        snapshot->front_brake_raw = ((uint16_t)d[0] << 8) | d[1];
        snapshot->seen_290 = true;
        return flags;

    case 0x450:
        snapshot->tc_button = (d[2] & 0x01) != 0;
        snapshot->seen_450 = true;
        return flags;

    case 0x540:
        /* Multiplexed by D0. Coolant = D0 == 0x02 frame, D6-D7 big-endian
           in 0.1 degC (2026-12-06 logs: 13.8-14.3 degC engine off, 92.5-102.8
           degC warm idle with a fan-like drop). D0 == 0x04 D2, used before,
           only toggles between ~0x10 and ~0x22 and is not a temperature. */
        if (d[0] == 0x02) {
            snapshot->coolant_raw = (uint16_t)(((uint16_t)d[6] << 8) | d[7]);
            snapshot->seen_coolant = true;
            flags |= CAN_DECODE_COOLANT;
        }
        snapshot->kickstand_up = (d[4] & 0x01) != 0;
        snapshot->kickstand_error = (d[4] & 0x80) != 0;
        snapshot->seen_540 = true;
        return flags;

    default:
        return CAN_DECODE_NONE;
    }
}
