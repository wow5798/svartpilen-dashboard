Svartpilen 701 Dashboard - CAN receive preparation

Implemented
- ESP32-S3 TWAI legacy driver (ESP-IDF 5.5.x)
- GPIO15 = CAN TX, GPIO16 = CAN RX (Waveshare board pin assignment)
- TWAI_MODE_LISTEN_ONLY: no CAN frames are transmitted and no ACK is sent
- Accept-all filter; raw standard/extended CAN frames are logged to UART
- CAN status indicator in the dashboard
- Selectable 125/250/500/1000 kbit/s bitrate in menuconfig

Important before connecting to the motorcycle
1. This project archive was based on the uploaded source project. Its main.c was the static v5 dashboard, not the separate simulation source from the earlier chat.
2. The default bitrate is 500 kbit/s only as a provisional compile/test setting. The motorcycle CAN bitrate and connector pinout have not been confirmed.
3. Do not connect CAN-H/CAN-L to the motorcycle until the exact vehicle connector pinout, bus bitrate, ground reference, and termination arrangement are verified.
4. The onboard CAN transceiver is used. Do not add a second transceiver in parallel.
5. Do not change CH422G EXIO5 in this code. Waveshare board variants differ; this source's board configuration has not established that EXIO5 controls CAN selection.
6. The board's 120-ohm termination setting must be checked against the actual vehicle bus. Do not enable an extra termination resistor by assumption.

Build
- Replace the project files with this archive's contents (excluding any local build directory).
- Run: idf.py reconfigure
- Run: idf.py build
- Review the first compiler error if the installed IDF package layout differs.

After flashing with the CAN connector disconnected
- The display should show CAN LISTEN if TWAI initialization succeeds.
- CAN LISTEN means the controller is running in listen-only mode; it does not prove a vehicle bus is connected or frames are being received.
- UART log tag: svartpilen_can
- When frames arrive, logs include frame format, CAN ID, DLC, and payload bytes.

This stage intentionally does not decode RPM, speed, gear, throttle, coolant, or voltage. Signal mapping requires captured frames from the correct vehicle bus.
