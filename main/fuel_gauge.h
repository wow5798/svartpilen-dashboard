#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/*
 * Virtual fuel gauge: remaining fuel estimated by integrating a fuel-flow
 * model over the CAN data, because the fuel level sender is wired to the
 * stock dash only and its value is not broadcast on CAN.
 *
 * - Capacity is 11.2 L: the fuel-tank recall replacement tank (Husqvarna
 *   HTB2012 / NHTSA 20V-170) has thicker walls and holds approx. 0.8 L
 *   less than the original 12 L tank. This bike has had the remedy done.
 * - Flow model uses the 0x120 RPM candidate and the throttle raw value:
 *     flow [L/h] = coeff * (rpm / 1000) * (0.10 + 0.90 * throttle / 255)
 *   plus a deceleration fuel-cut rule (throttle closed at or above
 *   2600 rpm -> 0) and a fixed idle flow (throttle closed at or below
 *   2000 rpm -> 0.55 L/h). This Euro 4 bus carries no MAP or injector
 *   pulse data, so the model is an estimate: expect a drift of roughly
 *   +/- 0.5-1.0 L per tank even after learning. Treat the last ~2 L as
 *   reserve.
 * - coeff is learned at each fill-up: the rider enters the amount the
 *   pump actually delivered, and coeff is moved halfway toward the value
 *   that would have predicted that amount exactly.
 * - State is kept in NVS with the same save policy as trip_odometer
 *   (periodic, on stop, and immediately on reset), so it survives the
 *   power loss that happens at every key-off.
 */
esp_err_t fuel_gauge_start(void);

typedef struct {
    bool valid;          /* false until fuel_gauge_start() succeeded */
    float remaining_l;   /* estimated remaining fuel */
    float capacity_l;    /* tank capacity in use */
    float consumed_l;    /* estimated consumption since the last reset */
    float coeff;         /* current model coefficient */
    bool low;            /* remaining_l <= low threshold */
    bool running;        /* engine currently running (model integrating) */
} fuel_gauge_view_t;

void fuel_gauge_get(fuel_gauge_view_t *view);

/* Fill-up reset, called from the UI (LVGL task). Thread-safe: the request
   is applied by the fuel task on its next cycle. actual_added_l is the
   amount the pump showed; pass <= 0 to reset without learning (amount
   unknown, or the tank was not filled to full). */
void fuel_gauge_reset_full(float actual_added_l);
