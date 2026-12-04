# Unknown-bytes screen

A second screen for on-bike CAN exploration, in the ESP-IDF / LVGL
codebase (this replaces the earlier Arduino sketch of the same idea).

## Navigation

- Dashboard: swipe left on the main area (below the header) to open.
- Unknown-bytes screen: swipe right anywhere below the header to go
  back.
- The header is excluded so the fuel cluster keeps its own touch
  target, and the swipe is ignored while the REFUEL overlay is open.

## What it shows

- Every byte of the known frames that the decoder does not fully
  consume: 42 of the 56 bytes, in two columns of 21 rows. Partly
  decoded bytes are tracked whole, because their undecoded bits are
  the point. Bytes the Enduro-based source asserts are "always 0"
  (0x12A D2/D4-D7, 0x290 D2-D7, 0x450 D0/D1/D3/D5-D7, 0x540 D5) are
  tracked as well: that was never verified on the Svartpilen, and
  0x540 is multiplexed on this bike, so D0 / D1 / D6 / D7 of 0x540
  are genuinely unexamined here. Not tracked, because the decoder
  fully consumes them: 0x120 D0-D2, 0x129 D0, 0x12B D0-D3 and D5-D7,
  0x290 D0-D1, 0x540 D2.
- The D7 bytes of 0x120 / 0x129 are known cycling counters
  (30, 50, 70... and 20, 40, 60...): their rows change constantly
  and their CHG counts grow at frame rate. That is expected.
- Per byte: CUR / MIN / MAX / RNG (MAX-MIN) / CHG (change count), all
  in hex except CHG. A row's text flashes orange for 1.5 s after its
  byte changes.
- Header: received frames per second and total frame count.
- Footer `OTHER IDS`: every frame ID outside the known seven, with its
  frame count. A dash-originated broadcast (for example a fuel level
  frame, if the Svartpilen dash sends one) would appear here.

## How it works

- `can_bus` gained a frame observer hook: every received non-RTR frame
  is passed to the observer from the CAN RX task before decoding, so
  counting happens at full bus rate (the known frames alone are about
  420 frames/s), not at the 5 Hz screen refresh.
- `can_unknown` keeps the statistics, publishes a view for the UI, and
  resets MIN/MAX automatically after 10 s of CAN silence (end of a
  ride leg). The RESET button on the screen resets manually.
- Read-only, like the rest of the dashboard: TWAI stays in
  `TWAI_MODE_LISTEN_ONLY`.

## Suggested checks while riding

Correlate actions with flashing rows at a stop: kill switch (0x120
D3), clutch (0x129 D1-D6), map button (0x450 D4 / 0x12A D1), TC button
(0x450 D2), front brake (0x12B D4), side stand (0x540 D4), leaning the
bike at a standstill (0x12B D4 neighbourhood), and a refuel (watch
OTHER IDS for a new ID).

## Not yet verified

- Not built or run on the device yet; first check is `idf.py build`
  together with the virtual fuel gauge on this branch.
- Columns are aligned by construction: each field is its own label at
  a fixed x offset, so the proportional Dinish font cannot drift the
  columns the way a single formatted string per row would.
