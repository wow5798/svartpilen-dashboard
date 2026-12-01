# Svartpilen 701 CAN implementation

## Implemented
- TWAI 500 kbit/s, 11-bit standard CAN frames, Listen Only.
- CAN IDs 0x120, 0x129, 0x12A, 0x12B, 0x290, 0x450 and 0x540.
- Datasheet byte order, masks and signed 12-bit angle decoding.
- Snapshot API with per-ID receive timestamps.
- LVGL refresh every 100 ms with stale-data timeouts.
- RPM prefers 0x540 and falls back to 0x120.
- Gear prefers 0x540 and falls back to 0x129.
- Coolant conversion uses raw / 10.0.
- Throttle is shown as raw 0-255, not an assumed percentage.

## Deliberately not converted
- Wheel speed: datasheet gives no km/h coefficient; 701-specific calibration is required.
- Front brake pressure: raw value only; no pressure coefficient is documented.
- Lean and tilt: decoded as signed 12-bit raw values; physical scale is not documented.
- Voltage and trip distance: not provided by the seven documented CAN IDs.
- RPM bar: left inactive because the datasheet does not define its full-scale value.

## Hardware safety
- TWAI remains in `TWAI_MODE_LISTEN_ONLY`.
- No CAN transmit or ECU write operation is implemented.
- Verify the physical CAN wiring and 500 kbit/s bus before connecting to the motorcycle.

## Integration
Replace the project's `main` component files with the supplied files. Keep the existing font source files and `components/waveshare_rgb_lcd_port.c`.
