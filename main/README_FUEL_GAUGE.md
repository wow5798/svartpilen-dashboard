# Virtual fuel gauge

## Why virtual

The fuel level sender is wired to the stock combination instrument only;
its value is not broadcast on CAN and the ECU never sees it, so neither
the documented CAN frames nor diagnostics can provide a fuel level.
This module estimates the remaining fuel instead: a fill-up reset sets
the gauge to full, and a fuel-flow model integrated over time subtracts
the estimated consumption.

## Implemented

- Header cluster in the free space between the "701" logo and the
  clock: `FUEL` label, 10 segments (green above 1/2, yellow above 1/4,
  red below), and the remaining litres at 0.1 L resolution. The value
  turns red at or below the 2.0 L low threshold.
- Tank capacity 11.2 L: the recall replacement tank (Husqvarna HTB2012 /
  NHTSA 20V-170, part 21007013100) is thicker-walled and holds approx.
  0.8 L less than the original 12 L tank. This bike has had the remedy.
- Flow model from the CAN snapshot (0x120, every 100 ms):
  - `flow [L/h] = coeff * (rpm / 1000) * (0.10 + 0.90 * throttle / 255)`
  - throttle closed and rpm >= 2600: flow = 0 (deceleration fuel cut)
  - throttle closed and rpm <= 2000: flow = 0.55 L/h (idle)
  - engine-off detection and throttle freshness use the same rules as
    the trip odometer and the THROTTLE display.
- Fill-up flow: hold the fuel cluster for 1.5 s to open the REFUEL
  overlay. `EST USED` is the estimated consumption since the last
  reset; adjust `ADDED` with -/+ to the amount the pump actually
  delivered, then `SET FULL`. A plain tap never opens it.
- Learning: on SET FULL with at least 2.0 L estimated consumption,
  coeff moves toward the value that would have predicted the entered
  pump amount exactly (clamped to 0.8-3.2): all the way on the first
  learning (the default 1.64 is untested), halfway on later ones to
  smooth out fill-ups that were not quite full. The count of learned
  fill-ups is stored with the state. Entering the pump amount on every
  fill-up keeps the gauge tracking.
  SET FULL with ADDED left at the estimate changes nothing.
- State (remaining, consumed since reset, coeff) is stored in NVS
  namespace `fuel` with the trip odometer's save policy: at most every
  60 s after 20 mL of change, 5 s after the engine stops, and
  immediately on reset. First boot shows empty until the first SET FULL.

## Accuracy

There is no MAP or injector pulse data on this Euro 4 bus, so the model
cannot be exact: expect roughly +/- 0.5-1.0 L of drift per tank even
after learning, and treat the last ~2 L as reserve. The analogue sender
tap (external I2C ADC on the sender signal) remains the accurate route
and could later be fused with this estimate (auto-correction at the
sender's full/reserve points).

## Hardware safety

- Read-only like the rest of the dashboard: the module consumes the CAN
  snapshot only. TWAI stays in `TWAI_MODE_LISTEN_ONLY`; nothing is
  transmitted and nothing is written to the ECU.

## Not yet verified

- Not built or run on the device yet; first check is `idf.py build`.
- The `+` glyph is assumed present in the Dinish semibold subsets (the
  `-` is already used by the clock and RPM placeholders). If it renders
  blank, regenerate the font or swap the button label.
- The default coeff (1.64, cruising near 24 km/L) is a starting point,
  not a measurement; the first fill-ups calibrate it.
