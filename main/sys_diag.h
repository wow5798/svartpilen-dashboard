#pragma once

/*
 * Crash diagnosis: logs why the chip last reset (panic, watchdog, brownout,
 * ...) at boot, then every 30 s the free stack of the app's tasks and the
 * free internal heap. Low-frequency logging only.
 */
void sys_diag_start(void);
